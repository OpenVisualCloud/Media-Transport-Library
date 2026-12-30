/*
 * mtl input and output devices with mtl_session.h
 * Copyright (c) 2026 Intel
 *
 * FFmpeg is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 *
 * FFmpeg is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public
 * License along with FFmpeg; if not, write to the Free Software
 * Foundation, Inc., 51 Franklin Street, Fifth Floor, Boston, MA 02110-1301 USA
 */

/* One device for each medium of mtl_session.h, input and output: mtl_session_video,
 * mtl_session_compressed and mtl_session_audio. Only for FFmpeg 7.0. */

#include <mtl/experimental/mtl_session.h>

#include "libavcodec/codec_desc.h"
#include "libavformat/demux.h"
#include "libavformat/internal.h"
#include "libavformat/mux.h"
#include "libavutil/avstring.h"
#include "libavutil/bprint.h"
#include "libavutil/opt.h"
#include "libavutil/pixdesc.h"

enum session_refused_slot {
  REFUSED_DMA_DEV,
  REFUSED_DMA_AUTO,
  REFUSED_PACING_WAY,
  REFUSED_PTP_ENABLE,
  REFUSED_PTP_PI,
  REFUSED_PTP_UNICAST,
  REFUSED_P_RX_QUEUES,
  REFUSED_P_TX_QUEUES,
  REFUSED_R_RX_QUEUES,
  REFUSED_R_TX_QUEUES,
  REFUSED_P2_RX_QUEUES,
  REFUSED_P2_TX_QUEUES,
  REFUSED_P3_RX_QUEUES,
  REFUSED_P3_TX_QUEUES,
  REFUSED_P4_RX_QUEUES,
  REFUSED_P4_TX_QUEUES,
  REFUSED_P5_RX_QUEUES,
  REFUSED_P5_TX_QUEUES,
  REFUSED_P6_RX_QUEUES,
  REFUSED_P6_TX_QUEUES,
  REFUSED_P7_RX_QUEUES,
  REFUSED_P7_TX_QUEUES,
  REFUSED_MAX,
};

typedef struct MtlSessionContext {
  const AVClass* class;
  /* the options */
  char* port[MTL_PORT_MAX];
  char* sip[MTL_PORT_MAX];
  char* leg_ip[MTL_SESSION_PORT_MAX];
  char* leg_port[MTL_SESSION_PORT_MAX];
  int udp_port;
  int payload_type;
  int frame_count;
  int timeout_s;
  int init_retry;
  int width, height;
  enum AVPixelFormat pix_fmt;
  AVRational fps;
  char* codec;
  int codec_threads;
  int codec_quality;
  float bpp;
  int sample_rate;
  int channels;
  int pcm_codec_id;
  int64_t ptime_us;
  char* refused[REFUSED_MAX];

  mtl_handle mt;
  mtl_session_handle session;
  struct mtl_frame* frame; /* output: the one that is being filled */
  size_t filled;
  uint64_t next_index; /* input: the media index that the next frame should have */
  int64_t pts;         /* input: the end of the last packet */
} MtlSessionContext;

static const struct {
  enum AVPixelFormat pix_fmt;
  enum st_frame_fmt frame_fmt;
  enum st20_fmt wire_fmt;
} session_pix_fmts[] = {
    {AV_PIX_FMT_YUV422P10LE, ST_FRAME_FMT_YUV422PLANAR10LE, ST20_FMT_YUV_422_10BIT},
    {AV_PIX_FMT_Y210LE, ST_FRAME_FMT_Y210, ST20_FMT_YUV_422_10BIT},
    {AV_PIX_FMT_YUV422P12LE, ST_FRAME_FMT_YUV422PLANAR12LE, ST20_FMT_YUV_422_12BIT},
    {AV_PIX_FMT_UYVY422, ST_FRAME_FMT_UYVY, ST20_FMT_YUV_422_8BIT},
    {AV_PIX_FMT_RGB24, ST_FRAME_FMT_RGB8, ST20_FMT_RGB_8BIT},
    {AV_PIX_FMT_YUV444P10LE, ST_FRAME_FMT_YUV444PLANAR10LE, ST20_FMT_YUV_444_10BIT},
    {AV_PIX_FMT_YUV444P12LE, ST_FRAME_FMT_YUV444PLANAR12LE, ST20_FMT_YUV_444_12BIT},
    {AV_PIX_FMT_GBRP10LE, ST_FRAME_FMT_GBRPLANAR10LE, ST20_FMT_RGB_10BIT},
    {AV_PIX_FMT_GBRP12LE, ST_FRAME_FMT_GBRPLANAR12LE, ST20_FMT_RGB_12BIT},
    /* the planes as they are, which is no pgroup of ST 2110-20: only MTL reads it */
    {AV_PIX_FMT_YUV420P, ST_FRAME_FMT_YUV420CUSTOM8, ST20_FMT_YUV_420_8BIT},
};

/* FFmpeg 7.0 has no AV_CODEC_ID_JPEGXS, the patch of SVT-JPEG-XS adds the codec. */
static const struct {
  const char* name;
  const char* ffmpeg_name;
  enum st22_codec codec;
  enum st_frame_fmt frame_fmt;
} session_codecs[] = {
    {"jpegxs", "jpegxs", ST22_CODEC_JPEGXS, ST_FRAME_FMT_JPEGXS_CODESTREAM},
    {"h264", "h264", ST22_CODEC_H264, ST_FRAME_FMT_H264_CODESTREAM},
    {"h264_cbr", "h264", ST22_CODEC_H264_CBR, ST_FRAME_FMT_H264_CBR_CODESTREAM},
    {"h265", "hevc", ST22_CODEC_H265, ST_FRAME_FMT_H265_CODESTREAM},
    {"h265_cbr", "hevc", ST22_CODEC_H265_CBR, ST_FRAME_FMT_H265_CBR_CODESTREAM},
};

static const struct {
  int64_t us;
  enum st30_ptime ptime;
} session_ptimes[] = {
    {1000, ST30_PTIME_1MS},    {125, ST30_PTIME_125US},  {250, ST30_PTIME_250US},
    {333, ST30_PTIME_333US},   {4000, ST30_PTIME_4MS},   {80, ST31_PTIME_80US},
    {1090, ST31_PTIME_1_09MS}, {140, ST31_PTIME_0_14MS}, {90, ST31_PTIME_0_09MS},
};

static int session_error(AVFormatContext* ctx, const char* call, int ret) {
  av_log(ctx, AV_LOG_ERROR, "%s: %s\n", call, mtl_last_error());
  return AVERROR(-ret);
}

/* ---- the configuration: the same for input and output ---- */

static int session_set_picture(AVFormatContext* ctx, struct mtl_session_config* c,
                               const AVCodecParameters* par, AVRational fps) {
  c->video.width = par->width;
  c->video.height = par->height;
  c->video.fps = st_frame_rate_to_st_fps(av_q2d(fps));
  if (c->video.fps == ST_FPS_MAX) {
    av_log(ctx, AV_LOG_ERROR, "ST 2110 has no frame rate %d/%d\n", fps.num, fps.den);
    return AVERROR(EINVAL);
  }
  return 0;
}

static int session_set_pixels(AVFormatContext* ctx, struct mtl_session_config* c,
                              const AVCodecParameters* par) {
  for (int i = 0; i < FF_ARRAY_ELEMS(session_pix_fmts); i++) {
    if (session_pix_fmts[i].pix_fmt != par->format) continue;
    c->video.frame_fmt = session_pix_fmts[i].frame_fmt;
    c->video.wire_fmt = session_pix_fmts[i].wire_fmt;
    return 0;
  }
  av_log(ctx, AV_LOG_ERROR, "MTL does not support the pixel format %s\n",
         par->format == AV_PIX_FMT_NONE ? "none" : av_get_pix_fmt_name(par->format));
  return AVERROR(EINVAL);
}

static int session_set_video(AVFormatContext* ctx, struct mtl_session_config* c,
                             AVCodecParameters* par, AVRational fps) {
  int ret = session_set_picture(ctx, c, par, fps);

  c->media = MTL_SESSION_VIDEO;
  return ret < 0 ? ret : session_set_pixels(ctx, c, par);
}

/* RAWVIDEO: a codec plugin of MTL has the codec. Else FFmpeg has it. */
static int session_set_compressed(AVFormatContext* ctx, struct mtl_session_config* c,
                                  AVCodecParameters* par, AVRational fps) {
  MtlSessionContext* s = ctx->priv_data;
  bool pixels = par->codec_id == AV_CODEC_ID_RAWVIDEO;
  const char* ffmpeg_name = NULL;
  int i = 0;
  int ret = session_set_picture(ctx, c, par, fps);

  if (ret < 0) return ret;
  if (!pixels && par->codec_id) ffmpeg_name = avcodec_get_name(par->codec_id);
  while (i < FF_ARRAY_ELEMS(session_codecs) &&
         ((s->codec && strcmp(s->codec, session_codecs[i].name)) ||
          (ffmpeg_name && strcmp(ffmpeg_name, session_codecs[i].ffmpeg_name))))
    i++;
  if (i == FF_ARRAY_ELEMS(session_codecs)) {
    av_log(ctx, AV_LOG_ERROR, "ST 2110-22 has no codec %s%s%s\n",
           s->codec ? s->codec : "", s->codec && ffmpeg_name ? " with a stream of " : "",
           ffmpeg_name ? ffmpeg_name : "");
    return AVERROR(EINVAL);
  }

  c->media = MTL_SESSION_COMPRESSED;
  c->codec.codec = session_codecs[i].codec;
  c->codec.threads = s->codec_threads;
  c->codec.quality = s->codec_quality;
  if (pixels) {
    if (c->dir == MTL_SESSION_TX)
      c->codec.codestream_size =
          (float)par->width * par->height * (s->bpp ? s->bpp : 3) / 8;
    ret = session_set_pixels(ctx, c, par);
    c->video.wire_fmt = 0;
    if (par->format == AV_PIX_FMT_YUV420P)
      c->video.frame_fmt = ST_FRAME_FMT_YUV420PLANAR8;
    return ret;
  }
  /* avcC and hvcC of MP4 start with 1: lengths in place of the start codes */
  if (par->extradata_size && par->extradata[0] == 1) {
    av_log(ctx, AV_LOG_ERROR,
           "A receiver cannot decode the stream as MP4 stores it, add -bsf:v "
           "%s_mp4toannexb\n",
           ffmpeg_name);
    return AVERROR(EINVAL);
  }
  c->video.frame_fmt = session_codecs[i].frame_fmt;
  c->codec.codestream_size = (float)par->width * par->height * (s->bpp ? s->bpp : 16) / 8;
  if (!par->codec_id) {
    const AVCodecDescriptor* desc =
        avcodec_descriptor_get_by_name(session_codecs[i].ffmpeg_name);
    if (!desc) {
      av_log(ctx, AV_LOG_ERROR,
             "This FFmpeg has no codec %s. With -pix_fmt a plugin of MTL decodes it\n",
             session_codecs[i].ffmpeg_name);
      return AVERROR_DECODER_NOT_FOUND;
    }
    par->codec_id = desc->id;
    /* the parser sets the key flag of the packets: -c copy starts at a key frame */
    ffstream(ctx->streams[0])->need_parsing = AVSTREAM_PARSE_HEADERS;
  }
  return 0;
}

static int session_set_audio(AVFormatContext* ctx, struct mtl_session_config* c,
                             const AVCodecParameters* par) {
  MtlSessionContext* s = ctx->priv_data;
  int i = 0;

  c->media = MTL_SESSION_AUDIO;
  c->audio.channels = FFMIN(par->ch_layout.nb_channels, UINT16_MAX);
  if (par->codec_id == AV_CODEC_ID_PCM_S24BE)
    c->audio.fmt = ST30_FMT_PCM24;
  else if (par->codec_id == AV_CODEC_ID_PCM_S16BE)
    c->audio.fmt = ST30_FMT_PCM16;
  else if (par->codec_id == AV_CODEC_ID_PCM_S8)
    c->audio.fmt = ST30_FMT_PCM8;
  else {
    av_log(ctx, AV_LOG_ERROR, "The codec is pcm_s24be, pcm_s16be or pcm_s8, not %s\n",
           avcodec_get_name(par->codec_id));
    return AVERROR(EINVAL);
  }
  if (par->sample_rate == 48000)
    c->audio.sampling = ST30_SAMPLING_48K;
  else if (par->sample_rate == 96000)
    c->audio.sampling = ST30_SAMPLING_96K;
  else if (par->sample_rate == 44100)
    c->audio.sampling = ST31_SAMPLING_44K;
  else {
    av_log(ctx, AV_LOG_ERROR, "The sample rate is 48000, 96000 or 44100, not %d\n",
           par->sample_rate);
    return AVERROR(EINVAL);
  }
  while (i < FF_ARRAY_ELEMS(session_ptimes) && session_ptimes[i].us != s->ptime_us) i++;
  if (i == FF_ARRAY_ELEMS(session_ptimes)) {
    av_log(ctx, AV_LOG_ERROR, "ST 2110-30 has no packet time of %" PRId64 " us\n",
           s->ptime_us);
    return AVERROR(EINVAL);
  }
  c->audio.ptime = session_ptimes[i].ptime;
  return 0;
}

static const char session_refused[] = "not possible with this device, use the old one";

/* The ports as the text of mtl_open(). A leg takes the port at its place, or its own. */
static int session_set_ports(AVFormatContext* ctx, struct mtl_session_config* c,
                             AVBPrint* ports) {
  MtlSessionContext* s = ctx->priv_data;
  const char* leg_port[MTL_PORT_MAX] = {NULL};
  const AVOption* o = NULL;
  int count = 0;

  /* FFmpeg itself does not tell of an unknown option of an output */
  while ((o = av_opt_next(s, o))) {
    /* the address: all refused options share this one text */
    if (o->help != session_refused || !*(char**)((char*)s + o->offset)) continue;
    av_log(ctx, AV_LOG_ERROR, "-%s is %s\n", o->name, session_refused);
    return AVERROR(ENOSYS);
  }
  for (int i = 0; i < MTL_PORT_MAX; i++) {
    if (!s->port[i]) {
      if (!s->sip[i]) continue;
      av_log(ctx, AV_LOG_ERROR, "The address %s has no port\n", s->sip[i]);
      return AVERROR(EINVAL);
    }
    av_bprintf(ports, "%s%s%s%s", count ? "," : "", s->port[i], s->sip[i] ? "=" : "",
               s->sip[i] ? s->sip[i] : "");
    leg_port[count++] = s->port[i];
  }
  for (int i = 0; i < MTL_SESSION_PORT_MAX; i++) {
    struct mtl_session_leg* leg = &c->leg[i];
    if (s->leg_port[i]) leg_port[i] = s->leg_port[i];
    if (s->leg_ip[i]) {
      av_strlcpy(leg->ip, s->leg_ip[i], sizeof(leg->ip));
      leg->udp_port = s->udp_port;
      /* MTL would take the second port of another device */
      if (count && !leg_port[i]) {
        av_log(ctx, AV_LOG_ERROR, "The path to %s has no port\n", s->leg_ip[i]);
        return AVERROR(EINVAL);
      }
    }
    if (leg_port[i] && (s->leg_ip[i] || s->leg_port[i]))
      av_strlcpy(leg->port, leg_port[i], sizeof(leg->port));
  }
  return av_bprint_is_complete(ports) ? 0 : AVERROR(ENOMEM);
}

static int session_open(AVFormatContext* ctx, struct mtl_session_config* c) {
  MtlSessionContext* s = ctx->priv_data;
  AVBPrint ports;
  int ret;

  c->size = sizeof(*c);
  c->name = c->dir == MTL_SESSION_TX ? ctx->oformat->name : ctx->iformat->name;
  c->payload_type = s->payload_type;
  c->frame_count = s->frame_count;
  av_bprint_init(&ports, 0, AV_BPRINT_SIZE_UNLIMITED);
  ret = session_set_ports(ctx, c, &ports);
  if (ret >= 0) {
    ret = mtl_open(ports.len ? ports.str : NULL, &s->mt);
    if (ret < 0) ret = session_error(ctx, "mtl_open", ret);
  }
  av_bprint_finalize(&ports, NULL);
  if (ret < 0) return ret;

  if (av_log_get_level() >= AV_LOG_VERBOSE) mtl_set_log_level(s->mt, MTL_LOG_LEVEL_INFO);
  ret = mtl_session_create(s->mt, c, &s->session);
  return ret < 0 ? session_error(ctx, "mtl_session_create", ret) : 0;
}

/* Also after a header that failed. */
static void session_close(AVFormatContext* ctx) {
  MtlSessionContext* s = ctx->priv_data;
  int ret;

  if (s->frame) mtl_frame_release(s->frame);
  s->frame = NULL;
  if (s->session) {
    /* the audio frames of a long queue have 10 ms each */
    ret = mtl_session_free(s->session, MTL_MS(1000 + 10 * s->frame_count));
    if (ret == -ETIMEDOUT) /* on a card the last picture always, although it is sent */
      av_log(ctx, AV_LOG_VERBOSE, "mtl_session_free: %s\n", mtl_last_error());
    else if (ret < 0)
      session_error(ctx, "mtl_session_free", ret);
  }
  s->session = NULL;
  if (s->mt && (ret = mtl_close(s->mt)) < 0) session_error(ctx, "mtl_close", ret);
  s->mt = NULL;
}

/* ---- input ---- */

static AVStream* session_new_stream(AVFormatContext* ctx, enum AVMediaType type,
                                    enum AVCodecID codec_id) {
  MtlSessionContext* s = ctx->priv_data;
  AVStream* st = avformat_new_stream(ctx, NULL);

  if (!st) return NULL;
  st->codecpar->codec_type = type;
  st->codecpar->codec_id = codec_id;
  if (type == AVMEDIA_TYPE_AUDIO) {
    st->codecpar->sample_rate = s->sample_rate;
    st->codecpar->ch_layout.nb_channels = s->channels;
    avpriv_set_pts_info(st, 64, 1, s->sample_rate);
  } else {
    st->codecpar->width = s->width;
    st->codecpar->height = s->height;
    st->codecpar->format = s->pix_fmt;
    st->avg_frame_rate = s->fps;
    avpriv_set_pts_info(st, 64, s->fps.den, s->fps.num);
  }
  return st;
}

static int session_read_video_header(AVFormatContext* ctx) {
  MtlSessionContext* s = ctx->priv_data;
  struct mtl_session_config c = {.dir = MTL_SESSION_RX};
  AVStream* st = session_new_stream(ctx, AVMEDIA_TYPE_VIDEO, AV_CODEC_ID_RAWVIDEO);
  int ret = st ? session_set_video(ctx, &c, st->codecpar, s->fps) : AVERROR(ENOMEM);

  return ret < 0 ? ret : session_open(ctx, &c);
}

static int session_read_compressed_header(AVFormatContext* ctx) {
  MtlSessionContext* s = ctx->priv_data;
  struct mtl_session_config c = {.dir = MTL_SESSION_RX};
  bool pixels = s->pix_fmt != AV_PIX_FMT_NONE;
  AVStream* st = session_new_stream(ctx, AVMEDIA_TYPE_VIDEO,
                                    pixels ? AV_CODEC_ID_RAWVIDEO : AV_CODEC_ID_NONE);
  int ret = st ? session_set_compressed(ctx, &c, st->codecpar, s->fps) : AVERROR(ENOMEM);

  return ret < 0 ? ret : session_open(ctx, &c);
}

static int session_read_audio_header(AVFormatContext* ctx) {
  MtlSessionContext* s = ctx->priv_data;
  struct mtl_session_config c = {.dir = MTL_SESSION_RX};
  AVStream* st = session_new_stream(ctx, AVMEDIA_TYPE_AUDIO, s->pcm_codec_id);
  int ret = st ? session_set_audio(ctx, &c, st->codecpar) : AVERROR(ENOMEM);

  return ret < 0 ? ret : session_open(ctx, &c);
}

static int session_read_packet(AVFormatContext* ctx, AVPacket* pkt) {
  MtlSessionContext* s = ctx->priv_data;
  AVCodecParameters* par = ctx->streams[0]->codecpar;
  const AVIOInterruptCB* interrupt = &ctx->interrupt_callback;
  int seconds = s->timeout_s ? s->timeout_s : 1;
  struct mtl_frame* frame;
  int64_t gap;
  int ret = -ETIMEDOUT;

  /* the sender can start later. FFmpeg reads again after an error: wait long once */
  seconds *= FFMAX(s->init_retry, 1);
  s->init_retry = 1;
  for (int i = 0; i < seconds * 10 && ret == -ETIMEDOUT; i++) {
    if (interrupt->callback && interrupt->callback(interrupt->opaque))
      return AVERROR_EXIT;
    ret = mtl_frame_acquire(s->session, &frame, MTL_MS(100));
  }
  if (ret == -ETIMEDOUT) {
    av_log(ctx, AV_LOG_ERROR, "No frame came in %d s\n", seconds);
    return AVERROR(ETIMEDOUT);
  }
  if (ret < 0) return session_error(ctx, "mtl_frame_acquire", ret);

  ret = av_new_packet(pkt, frame->data_size);
  if (ret >= 0) {
    memcpy(pkt->data, frame->addr[0], frame->data_size);
    pkt->duration = par->codec_type == AVMEDIA_TYPE_AUDIO
                        ? av_get_audio_frame_duration2(par, pkt->size)
                        : 1;
    /* A lost frame is a gap. Less than 1 s back is jitter, and the next frames make up
     * for it. More is a new sender. */
    gap = frame->media_index - s->next_index;
    if (!s->pts || gap * av_q2d(ctx->streams[0]->time_base) < -1) {
      s->next_index = frame->media_index;
      gap = 0;
    }
    gap = FFMAX(gap, 0);
    pkt->pts = pkt->dts = s->pts + gap;
    pkt->pos = 0; /* with -1 a parser removes the timestamps of the first packet */
    s->pts += gap + pkt->duration;
    s->next_index += gap + pkt->duration;
  }
  mtl_frame_release(frame);
  if (ret < 0) return ret;
  return 0;
}

static int session_read_close(AVFormatContext* ctx) {
  MtlSessionContext* s = ctx->priv_data;
  struct mtl_session_status st;

  if (s->session && !mtl_session_get_status(s->session, &st, sizeof(st))) {
    /* -1: not counted, as MTL_NOT_COUNTED */
    int64_t lost =
        st.frames_total == MTL_NOT_COUNTED
            ? -1
            : st.frames_total - st.frames_ok - st.frames_damaged - st.frames_under_way;
    av_log(ctx, AV_LOG_INFO,
           "Frames: %" PRId64 " ok, %" PRId64 " damaged, %" PRId64
           " lost. Packets missing: %" PRId64,
           st.frames_ok, st.frames_damaged, lost, st.pkts_unrecovered);
    if (st.pkts_no_buffer != MTL_NOT_COUNTED)
      av_log(ctx, AV_LOG_INFO, ", without a free frame: %" PRIu64, st.pkts_no_buffer);
    av_log(ctx, AV_LOG_INFO, "\n");
  }
  session_close(ctx);
  return 0;
}

/* ---- output ---- */

static int session_write_video_header(AVFormatContext* ctx) {
  struct mtl_session_config c = {.dir = MTL_SESSION_TX};
  AVStream* st = ctx->streams[0];
  int ret = session_set_video(ctx, &c, st->codecpar, st->avg_frame_rate);

  return ret < 0 ? ret : session_open(ctx, &c);
}

static int session_write_compressed_header(AVFormatContext* ctx) {
  struct mtl_session_config c = {.dir = MTL_SESSION_TX};
  AVStream* st = ctx->streams[0];
  int ret = session_set_compressed(ctx, &c, st->codecpar, st->avg_frame_rate);

  return ret < 0 ? ret : session_open(ctx, &c);
}

static int session_write_audio_header(AVFormatContext* ctx) {
  struct mtl_session_config c = {.dir = MTL_SESSION_TX};
  int ret = session_set_audio(ctx, &c, ctx->streams[0]->codecpar);

  return ret < 0 ? ret : session_open(ctx, &c);
}

static int session_get_frame(AVFormatContext* ctx) {
  MtlSessionContext* s = ctx->priv_data;
  int ret;

  if (s->frame) return 0;
  ret = mtl_frame_acquire(s->session, &s->frame, MTL_MS(1000));
  if (ret == -ETIMEDOUT) {
    av_log(ctx, AV_LOG_ERROR, "MTL sent no frame in 1 s\n");
    return AVERROR(ETIMEDOUT);
  }
  s->filled = 0;
  return ret < 0 ? session_error(ctx, "mtl_frame_acquire", ret) : 0;
}

static int session_send_frame(AVFormatContext* ctx) {
  MtlSessionContext* s = ctx->priv_data;
  int ret = mtl_frame_submit(s->session, s->frame, 0);

  if (ret < 0) return session_error(ctx, "mtl_frame_submit", ret);
  ret = mtl_frame_release(s->frame);
  s->frame = NULL;
  return ret < 0 ? session_error(ctx, "mtl_frame_release", ret) : 0;
}

/* A packet is a picture. */
static int session_write_picture(AVFormatContext* ctx, AVPacket* pkt) {
  MtlSessionContext* s = ctx->priv_data;
  int ret = session_get_frame(ctx);

  if (ret < 0) return ret;
  if (pkt->size > s->frame->buffer_size) {
    av_log(ctx, AV_LOG_ERROR, "The packet has %d bytes, but a frame has at most %zu\n",
           pkt->size, s->frame->buffer_size);
    return AVERROR(EINVAL);
  }
  memcpy(s->frame->addr[0], pkt->data, pkt->size);
  s->frame->data_size = pkt->size;
  return session_send_frame(ctx);
}

/* A packet has any number of samples. */
static int session_write_samples(AVFormatContext* ctx, AVPacket* pkt) {
  MtlSessionContext* s = ctx->priv_data;

  for (int done = 0, size; done < pkt->size; done += size) {
    int ret = session_get_frame(ctx);
    if (ret < 0) return ret;
    size = FFMIN(pkt->size - done, s->frame->buffer_size - s->filled);
    memcpy((uint8_t*)s->frame->addr[0] + s->filled, pkt->data + done, size);
    s->filled += size;
    if (s->filled == s->frame->buffer_size && (ret = session_send_frame(ctx)) < 0)
      return ret;
  }
  return 0;
}

/* Silence after the last samples. */
static int session_write_audio_trailer(AVFormatContext* ctx) {
  MtlSessionContext* s = ctx->priv_data;

  if (!s->frame) return 0;
  memset((uint8_t*)s->frame->addr[0] + s->filled, 0, s->frame->buffer_size - s->filled);
  return session_send_frame(ctx);
}

/* ---- the options: the names of the old devices ---- */

#define OFFSET(x) offsetof(MtlSessionContext, x)
#define DEC AV_OPT_FLAG_DECODING_PARAM
#define ENC AV_OPT_FLAG_ENCODING_PARAM

// clang-format off
#define SESSION_TEXT(name, help, field, flags) \
  {name, help, OFFSET(field), AV_OPT_TYPE_STRING, {.str = NULL}, 0, 0, flags}
#define SESSION_INT(name, help, field, value, min, max, flags) \
  {name, help, OFFSET(field), AV_OPT_TYPE_INT, {.i64 = value}, min, max, flags}
#define SESSION_CONST(name, value, flags, unit) \
  {name, NULL, 0, AV_OPT_TYPE_CONST, {.i64 = value}, 0, 0, flags, unit}
#define SESSION_PORT(name, i, flags)                                                  \
  SESSION_TEXT(name "_port", "port, for example 0000:af:01.0 or kernel:lo", port[i], flags), \
  SESSION_TEXT(name "_sip", "IP address of the " name "_port", sip[i], flags)
#define SESSION_REFUSED(name, slot, flags) SESSION_TEXT(name, session_refused, refused[REFUSED_##slot], flags)
#define SESSION_QUEUES(rx, tx, port, flags)                                              \
  SESSION_REFUSED(rx, port##_RX_QUEUES, flags),                                          \
  SESSION_REFUSED(tx, port##_TX_QUEUES, flags)

#define SESSION_COMMON_OPTIONS(max_frames, flags)                                        \
  SESSION_PORT("p", 0, flags),                                                           \
  SESSION_PORT("r", 1, flags),                                                           \
  SESSION_INT("udp_port", "UDP port", udp_port, 20000, 1, UINT16_MAX, flags),            \
  SESSION_INT("payload_type", "payload type, 0: input: any, output: 96", payload_type, 112, 0, 127, flags), \
  SESSION_INT("fb_cnt", "number of frame buffers", frame_count, 3, 3, max_frames, flags), \
  SESSION_REFUSED("dma_dev", DMA_DEV, flags),                                            \
  SESSION_REFUSED("dma_auto", DMA_AUTO, flags),                                          \
  SESSION_REFUSED("pacing_way", PACING_WAY, flags),                                      \
  SESSION_QUEUES("rx_queues", "tx_queues", P, flags),                                    \
  SESSION_QUEUES("r_rx_queues", "r_tx_queues", R, flags)

#define SESSION_RX_OPTIONS                                                               \
  SESSION_COMMON_OPTIONS(8, DEC),                                                        \
  SESSION_TEXT("p_rx_ip", "multicast group, or address of the sender", leg_ip[0], DEC),  \
  SESSION_TEXT("r_rx_ip", "the same for the redundant path on the r_port", leg_ip[1], DEC), \
  SESSION_INT("timeout_s", "seconds to wait for a frame, 0: 1", timeout_s, 0, 0, 600, DEC), \
  SESSION_INT("init_retry", "wait so many times for the first frame", init_retry, 5, 0, 60, DEC)

#define SESSION_TX_OPTIONS(max_frames)                                                   \
  SESSION_COMMON_OPTIONS(max_frames, ENC),                                               \
  SESSION_PORT("p2", 2, ENC), SESSION_PORT("p3", 3, ENC), SESSION_PORT("p4", 4, ENC),    \
  SESSION_PORT("p5", 5, ENC), SESSION_PORT("p6", 6, ENC), SESSION_PORT("p7", 7, ENC),    \
  SESSION_TEXT("p_tx_ip", "address to send to", leg_ip[0], ENC),                         \
  SESSION_TEXT("r_tx_ip", "address for the redundant path", leg_ip[1], ENC),             \
  SESSION_TEXT("p_tx_port", "send on this one of the ports", leg_port[0], ENC),          \
  SESSION_TEXT("r_tx_port", "the same for the redundant path", leg_port[1], ENC),        \
  SESSION_REFUSED("ptp_enable", PTP_ENABLE, ENC),                                        \
  SESSION_REFUSED("ptp_pi", PTP_PI, ENC),                                                \
  SESSION_REFUSED("ptp_unicast", PTP_UNICAST, ENC),                                      \
  SESSION_QUEUES("p2_rx_queues", "p2_tx_queues", P2, ENC),                               \
  SESSION_QUEUES("p3_rx_queues", "p3_tx_queues", P3, ENC),                               \
  SESSION_QUEUES("p4_rx_queues", "p4_tx_queues", P4, ENC),                               \
  SESSION_QUEUES("p5_rx_queues", "p5_tx_queues", P5, ENC),                               \
  SESSION_QUEUES("p6_rx_queues", "p6_tx_queues", P6, ENC),                               \
  SESSION_QUEUES("p7_rx_queues", "p7_tx_queues", P7, ENC)

/* FFmpeg gives -pix_fmt as pixel_format, other programs can use both names */
#define SESSION_PICTURE_OPTIONS(default_fmt)                                             \
  {"video_size", "size of the picture", OFFSET(width), AV_OPT_TYPE_IMAGE_SIZE, {.str = "1920x1080"}, 0, 0, DEC}, \
  {"pixel_format", "pixel format of the packets", OFFSET(pix_fmt), AV_OPT_TYPE_PIXEL_FMT, {.i64 = default_fmt}, -1, INT_MAX, DEC}, \
  {"pix_fmt", "pixel format of the packets", OFFSET(pix_fmt), AV_OPT_TYPE_PIXEL_FMT, {.i64 = default_fmt}, -1, INT_MAX, DEC}, \
  {"fps", "frame rate", OFFSET(fps), AV_OPT_TYPE_RATIONAL, {.dbl = 59.94}, 0, 1000, DEC}

#define SESSION_CODEC_OPTIONS(flags)                                                     \
  SESSION_TEXT("st22_codec", "jpegxs, h264, h264_cbr, h265 or h265_cbr", codec, flags),  \
  SESSION_INT("codec_thread_cnt", "threads of the codec plugin, 0: it chooses", codec_threads, 0, 0, 64, flags)

#define SESSION_PTIME_OPTION(flags)                                                      \
  {"ptime", "packet time, for example 1ms or 125us", OFFSET(ptime_us), AV_OPT_TYPE_DURATION, {.i64 = 1000}, 0, INT_MAX, flags}

static const AVOption session_rx_video_options[] = {
    SESSION_RX_OPTIONS,
    SESSION_PICTURE_OPTIONS(AV_PIX_FMT_YUV422P10LE),
    {NULL},
};

static const AVOption session_rx_compressed_options[] = {
    SESSION_RX_OPTIONS,
    SESSION_PICTURE_OPTIONS(AV_PIX_FMT_NONE),
    SESSION_CODEC_OPTIONS(DEC),
    {NULL},
};

static const AVOption session_rx_audio_options[] = {
    SESSION_RX_OPTIONS,
    SESSION_PTIME_OPTION(DEC),
    SESSION_INT("sample_rate", "sample rate", sample_rate, 48000, 1, INT_MAX, DEC),
    SESSION_INT("channels", "number of channels", channels, 2, 1, UINT16_MAX, DEC),
    {"pcm_fmt", "sample format", OFFSET(pcm_codec_id), AV_OPT_TYPE_INT, {.i64 = AV_CODEC_ID_PCM_S24BE}, 0, INT_MAX, DEC, "pcm_fmt"},
    SESSION_CONST("pcm24", AV_CODEC_ID_PCM_S24BE, DEC, "pcm_fmt"),
    SESSION_CONST("pcm16", AV_CODEC_ID_PCM_S16BE, DEC, "pcm_fmt"),
    SESSION_CONST("pcm8", AV_CODEC_ID_PCM_S8, DEC, "pcm_fmt"),
    {NULL},
};

static const AVOption session_tx_video_options[] = {
    SESSION_TX_OPTIONS(8),
    {NULL},
};

static const AVOption session_tx_compressed_options[] = {
    SESSION_TX_OPTIONS(8),
    SESSION_CODEC_OPTIONS(ENC),
    {"bpp", "most bits per pixel, 0: 3 with a codec plugin, else 16", OFFSET(bpp), AV_OPT_TYPE_FLOAT, {.dbl = 0}, 0, 16, ENC},
    {"st22_quality", "mode of the codec plugin", OFFSET(codec_quality), AV_OPT_TYPE_INT, {.i64 = ST22_QUALITY_MODE_SPEED}, 0, ST22_QUALITY_MODE_MAX - 1, ENC, "quality"},
    SESSION_CONST("speed", ST22_QUALITY_MODE_SPEED, ENC, "quality"),
    SESSION_CONST("quality", ST22_QUALITY_MODE_QUALITY, ENC, "quality"),
    {NULL},
};

static const AVOption session_tx_audio_options[] = {
    SESSION_TX_OPTIONS(8000),
    SESSION_PTIME_OPTION(ENC),
    {NULL},
};
// clang-format on

/* ---- the devices ---- */

#define SESSION_CLASS(dir, media, category_)               \
  static const AVClass session_##dir##_##media##_class = { \
      .class_name = "mtl_session_" #media " " #dir,        \
      .item_name = av_default_item_name,                   \
      .option = session_##dir##_##media##_options,         \
      .version = LIBAVUTIL_VERSION_INT,                    \
      .category = category_,                               \
  }

#define SESSION_DEMUXER(media, text)                        \
  SESSION_CLASS(rx, media, AV_CLASS_CATEGORY_DEVICE_INPUT); \
  const FFInputFormat ff_mtl_session_##media##_demuxer = {  \
      .p.name = "mtl_session_" #media,                      \
      .p.long_name = NULL_IF_CONFIG_SMALL(text),            \
      .p.flags = AVFMT_NOFILE | AVFMT_TS_DISCONT,           \
      .p.priv_class = &session_rx_##media##_class,          \
      .priv_data_size = sizeof(MtlSessionContext),          \
      .flags_internal = FF_INFMT_FLAG_INIT_CLEANUP,         \
      .read_header = session_read_##media##_header,         \
      .read_packet = session_read_packet,                   \
      .read_close = session_read_close,                     \
  }

#define SESSION_MUXER(media, text, ...)                      \
  SESSION_CLASS(tx, media, AV_CLASS_CATEGORY_DEVICE_OUTPUT); \
  const FFOutputFormat ff_mtl_session_##media##_muxer = {    \
      .p.name = "mtl_session_" #media,                       \
      .p.long_name = NULL_IF_CONFIG_SMALL(text),             \
      .p.flags = AVFMT_NOFILE,                               \
      .p.priv_class = &session_tx_##media##_class,           \
      .priv_data_size = sizeof(MtlSessionContext),           \
      .write_header = session_write_##media##_header,        \
      .deinit = session_close,                               \
      __VA_ARGS__,                                           \
  }

SESSION_DEMUXER(video, "ST 2110-20 video input, mtl_session.h");
SESSION_DEMUXER(compressed, "ST 2110-22 compressed video input, mtl_session.h");
SESSION_DEMUXER(audio, "ST 2110-30 audio input, mtl_session.h");
SESSION_MUXER(video, "ST 2110-20 video output, mtl_session.h",
              .p.video_codec = AV_CODEC_ID_RAWVIDEO,
              .flags_internal = FF_OFMT_FLAG_MAX_ONE_OF_EACH |
                                FF_OFMT_FLAG_ONLY_DEFAULT_CODECS,
              .write_packet = session_write_picture);
SESSION_MUXER(compressed, "ST 2110-22 compressed video output, mtl_session.h",
              .p.video_codec = AV_CODEC_ID_RAWVIDEO,
              .flags_internal = FF_OFMT_FLAG_MAX_ONE_OF_EACH,
              .write_packet = session_write_picture);
SESSION_MUXER(audio, "ST 2110-30 audio output, mtl_session.h",
              .p.audio_codec = AV_CODEC_ID_PCM_S24BE,
              .flags_internal = FF_OFMT_FLAG_MAX_ONE_OF_EACH,
              .write_packet = session_write_samples,
              .write_trailer = session_write_audio_trailer);
