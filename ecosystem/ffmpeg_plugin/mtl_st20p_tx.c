/*
 * mtl st2110-20 video muxer
 * Copyright (c) 2024 Intel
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

#include "libavutil/frame.h"
#include "mtl_common.h"

typedef struct mtlSt20pMuxerContext {
  const AVClass* class; /**< Class for private options. */

  int idx;
  /* arguments for devices */
  StDevArgs devArgs;
  /* arguments for session port */
  StTxSessionPortArgs portArgs;
  /* arguments for session */
  int fb_cnt;
  int numa_socket;
  int width;
  int height;
  enum AVPixelFormat pixel_format;
  AVRational framerate;
  mtl_handle dev_handle;
  st20p_tx_handle tx_handle;

  int64_t frame_counter;
  int frame_size;
  int wrapped_frame;
  int tx_copy_once;
  void* copied_frames[8];
  int copied_frames_cnt;
} mtlSt20pMuxerContext;

static int mtl_st20p_write_close(AVFormatContext* ctx) {
  mtlSt20pMuxerContext* s = ctx->priv_data;

  dbg("%s(%d), start\n", __func__, s->idx);
  // Destroy tx session
  if (s->tx_handle) {
    st20p_tx_free(s->tx_handle);
    s->tx_handle = NULL;
    dbg(ctx, "%s(%d), st20p_tx_free succ\n", __func__, s->idx);
  }

  // Destroy device
  if (s->dev_handle) {
    mtl_instance_put(ctx, s->dev_handle);
    s->dev_handle = NULL;
  }

  info(ctx, "%s(%d), frame_counter %" PRId64 "\n", __func__, s->idx, s->frame_counter);
  return 0;
}

static bool mtl_st20p_copy_needed(mtlSt20pMuxerContext* s, void* addr) {
  if (!s->tx_copy_once) return true;
  for (int i = 0; i < s->copied_frames_cnt; i++) {
    if (s->copied_frames[i] == addr) return false;
  }
  if (s->copied_frames_cnt < (int)MTL_ARRAY_SIZE(s->copied_frames))
    s->copied_frames[s->copied_frames_cnt++] = addr;
  return true;
}

static int mtl_st20p_write_header(AVFormatContext* ctx) {
  mtlSt20pMuxerContext* s = ctx->priv_data;
  struct st20p_tx_ops ops_tx;
  int ret;

  dbg(ctx, "%s, start\n", __func__);
  memset(&ops_tx, 0, sizeof(ops_tx));

  ret = mtl_parse_tx_port(ctx, &s->devArgs, &s->portArgs, &ops_tx.port);
  if (ret < 0) {
    err(ctx, "%s, parse tx port fail\n", __func__);
    return AVERROR(EIO);
  }

  ops_tx.flags |= ST20P_TX_FLAG_BLOCK_GET;

  ops_tx.width = s->width = ctx->streams[0]->codecpar->width;
  ops_tx.height = s->height = ctx->streams[0]->codecpar->height;
  s->framerate = mtl_tx_stream_framerate(ctx->streams[0]);
  ops_tx.fps = framerate_to_st_fps(s->framerate);
  if (ops_tx.fps == ST_FPS_MAX) {
    err(ctx, "%s, frame rate %d/%d is not supported, give -r\n", __func__,
        s->framerate.num, s->framerate.den);
    return AVERROR(EINVAL);
  }

  s->pixel_format = ctx->streams[0]->codecpar->format;
  s->wrapped_frame = ctx->streams[0]->codecpar->codec_id == AV_CODEC_ID_WRAPPED_AVFRAME;

  /* transport_fmt is hardcode now */
  switch (s->pixel_format) {
    case AV_PIX_FMT_YUV422P10LE:
      ops_tx.input_fmt = ST_FRAME_FMT_YUV422PLANAR10LE;
      ops_tx.transport_fmt = ST20_FMT_YUV_422_10BIT;
      break;
    case AV_PIX_FMT_Y210LE:
      ops_tx.input_fmt = ST_FRAME_FMT_Y210;
      ops_tx.transport_fmt = ST20_FMT_YUV_422_10BIT;
      break;
    case AV_PIX_FMT_YUV422P12LE:
      ops_tx.input_fmt = ST_FRAME_FMT_YUV422PLANAR12LE;
      ops_tx.transport_fmt = ST20_FMT_YUV_422_12BIT;
      break;
    case AV_PIX_FMT_UYVY422:
      ops_tx.input_fmt = ST_FRAME_FMT_UYVY;
      ops_tx.transport_fmt = ST20_FMT_YUV_422_8BIT;
      break;
    case AV_PIX_FMT_RGB24:
      ops_tx.input_fmt = ST_FRAME_FMT_RGB8;
      ops_tx.transport_fmt = ST20_FMT_RGB_8BIT;
      break;
    case AV_PIX_FMT_YUV444P10LE:
      ops_tx.input_fmt = ST_FRAME_FMT_YUV444PLANAR10LE;
      ops_tx.transport_fmt = ST20_FMT_YUV_444_10BIT;
      break;
    case AV_PIX_FMT_YUV444P12LE:
      ops_tx.input_fmt = ST_FRAME_FMT_YUV444PLANAR12LE;
      ops_tx.transport_fmt = ST20_FMT_YUV_444_12BIT;
      break;
    case AV_PIX_FMT_GBRP10LE:
      ops_tx.input_fmt = ST_FRAME_FMT_GBRPLANAR10LE;
      ops_tx.transport_fmt = ST20_FMT_RGB_10BIT;
      break;
    case AV_PIX_FMT_GBRP12LE:
      ops_tx.input_fmt = ST_FRAME_FMT_GBRPLANAR12LE;
      ops_tx.transport_fmt = ST20_FMT_RGB_12BIT;
      break;
    case AV_PIX_FMT_YUV420P:
      /* MTL-to-MTL passthrough only: YUV420CUSTOM8 sends the planar I420
       * buffer straight onto the wire as ST20_FMT_YUV_420_8BIT payload
       * without any conversion (st_frame_fmt_equal_transport() returns true).
       * The wire bytes are NOT a SMPTE ST 2110-20:2022 §6.2.5 Table 3
       * pgroup (which mandates 6-octet/4-pixel Y'00-Y'01-Y'10-Y'11-CB'00-CR'00
       * interleaving), so this format is not interoperable with third-party
       * ST 2110-20 receivers. Use only for MTL-to-MTL transport. */
      ops_tx.input_fmt = ST_FRAME_FMT_YUV420CUSTOM8;
      ops_tx.transport_fmt = ST20_FMT_YUV_420_8BIT;
      break;
    default:
      err(ctx, "%s, unsupported pixel format: %d\n", __func__, s->pixel_format);
      return AVERROR(EINVAL);
  }

  mtl_session_numa_socket(s->numa_socket, ST20P_TX_FLAG_FORCE_NUMA, &ops_tx.flags,
                          &ops_tx.socket_id);
  ops_tx.name = "st20p_ffmpge";
  ops_tx.priv = s;  // Handle of priv_data registered to lib
  ops_tx.device = ST_PLUGIN_DEVICE_AUTO;
  dbg(ctx, "%s, fb_cnt: %d\n", __func__, s->fb_cnt);
  ops_tx.framebuff_cnt = s->fb_cnt;

  // get mtl dev
  s->dev_handle = mtl_dev_get(ctx, &s->devArgs, &s->idx);
  if (!s->dev_handle) {
    err(ctx, "%s, mtl dev get fail\n", __func__);
    return AVERROR(EIO);
  }

  ret = mtl_start(s->dev_handle);
  if (ret < 0) {
    err(ctx, "%s, mtl start fail %d\n", __func__, ret);
    mtl_st20p_write_close(ctx);
    return AVERROR(EIO);
  }

  s->tx_handle = st20p_tx_create(s->dev_handle, &ops_tx);
  if (!s->tx_handle) {
    err(ctx, "%s, st20p_tx_create failed\n", __func__);
    mtl_st20p_write_close(ctx);
    return AVERROR(EIO);
  }

  s->frame_size = st20p_tx_frame_size(s->tx_handle);
  info(ctx, "%s(%d), tx_handle %p\n", __func__, s->idx, s->tx_handle);
  return 0;
}

static int mtl_st20p_copy_wrapped_frame(AVFormatContext* ctx, mtlSt20pMuxerContext* s,
                                        const AVFrame* src, struct st_frame* frame) {
  if ((src->format != s->pixel_format) || (src->width != s->width) ||
      (src->height != s->height)) {
    err(ctx, "%s(%d), frame %dx%d format %d, the stream is %dx%d format %d\n", __func__,
        s->idx, src->width, src->height, src->format, s->width, s->height,
        s->pixel_format);
    return AVERROR(EINVAL);
  }
  return mtl_st_frame_copy_avframe(frame, (const uint8_t* const*)src->data, src->linesize,
                                   s->pixel_format, s->width, s->height);
}

static int mtl_st20p_write_packet(AVFormatContext* ctx, AVPacket* pkt) {
  mtlSt20pMuxerContext* s = ctx->priv_data;
  struct st_frame* frame;
  int ret = 0;
  int expected_size = s->wrapped_frame ? (int)sizeof(AVFrame) : s->frame_size;

  if (pkt->size != expected_size) {
    err(ctx, "%s(%d), unexpected pkt size: %d (%d expected)\n", __func__, s->idx,
        pkt->size, expected_size);
    return AVERROR(EIO);
  }

  dbg("%s(%d), start\n", __func__, s->idx);
  frame = st20p_tx_get_frame(s->tx_handle);
  if (!frame) {
    info(ctx, "%s(%d), st20p_tx_get_frame timeout\n", __func__, s->idx);
    return AVERROR(EIO);
  }
  dbg(ctx, "%s(%d), st20p_tx_get_frame: %p\n", __func__, s->idx, frame);

  /* todo: zero copy with external frame mode */
  if (mtl_st20p_copy_needed(s, frame->addr[0])) {
    if (s->wrapped_frame)
      ret = mtl_st20p_copy_wrapped_frame(ctx, s, (const AVFrame*)pkt->data, frame);
    else
      mtl_memcpy(frame->addr[0], pkt->data, s->frame_size);
    if (ret < 0) {
      st20p_tx_put_frame_abort(s->tx_handle, frame);
      return ret;
    }
  }

  st20p_tx_put_frame(s->tx_handle, frame);
  s->frame_counter++;
  dbg(ctx, "%s(%d), frame counter %" PRId64 "\n", __func__, s->idx, s->frame_counter);
  return 0;
}

#define OFFSET(x) offsetof(mtlSt20pMuxerContext, x)
#define ENC AV_OPT_FLAG_ENCODING_PARAM
static const AVOption mtl_st20p_tx_options[] = {
    // mtl dev port info
    MTL_TX_DEV_ARGS,
    // mtl tx port info
    MTL_TX_PORT_ARGS,
    {"numa_socket",
     "NUMA socket of the session frames, -1 for the socket of the NIC",
     OFFSET(numa_socket),
     AV_OPT_TYPE_INT,
     {.i64 = -1},
     -1,
     INT_MAX,
     ENC},
    {"fb_cnt",
     "Frame buffer count",
     OFFSET(fb_cnt),
     AV_OPT_TYPE_INT,
     {.i64 = 3},
     3,
     8,
     ENC},
    {"tx_copy_once",
     "copy a packet into each frame buffer once, then send the buffers again",
     OFFSET(tx_copy_once),
     AV_OPT_TYPE_BOOL,
     {.i64 = 0},
     0,
     1,
     ENC},
    {NULL},
};

static const AVClass mtl_st20p_muxer_class = {
    .class_name = "mtl_st20p muxer",
    .item_name = av_default_item_name,
    .option = mtl_st20p_tx_options,
    .version = LIBAVUTIL_VERSION_INT,
    .category = AV_CLASS_CATEGORY_DEVICE_OUTPUT,
};

#ifdef MTL_FFMPEG_4_4
AVOutputFormat ff_mtl_st20p_muxer = {
    .name = "mtl_st20p",
    .long_name = NULL_IF_CONFIG_SMALL("mtl st20p output device"),
    .priv_data_size = sizeof(mtlSt20pMuxerContext),
    .write_header = mtl_st20p_write_header,
    .write_packet = mtl_st20p_write_packet,
    .write_trailer = mtl_st20p_write_close,
    .video_codec = AV_CODEC_ID_RAWVIDEO,
    .flags = AVFMT_NOFILE,
    .control_message = NULL,
    .priv_class = &mtl_st20p_muxer_class,
};
#else
const FFOutputFormat ff_mtl_st20p_muxer = {
    .p.name = "mtl_st20p",
    .p.long_name = NULL_IF_CONFIG_SMALL("mtl st20p output device"),
    .priv_data_size = sizeof(mtlSt20pMuxerContext),
    .write_header = mtl_st20p_write_header,
    .write_packet = mtl_st20p_write_packet,
    .write_trailer = mtl_st20p_write_close,
    .p.video_codec = AV_CODEC_ID_RAWVIDEO,
    .p.flags = AVFMT_NOFILE,
    .p.priv_class = &mtl_st20p_muxer_class,
};
#endif
