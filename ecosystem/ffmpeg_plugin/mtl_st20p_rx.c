/*
 * mtl st2110-20 demuxer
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

#include "mtl_common.h"
#ifdef MTL_GPU_DIRECT_ENABLED
#include <mtl_gpu_direct/gpu.h>
#endif /* MTL_GPU_DIRECT_ENABLED */

#define MTL_ST20P_RX_TS_EPOCH (0)
#define MTL_ST20P_RX_TS_COUNTER (1)

typedef struct MtlSt20pDemuxerContext {
  const AVClass* class; /**< Class for private options. */

  int idx;
  /* arguments for devices */
  StDevArgs devArgs;
  /* arguments for session port */
  StRxSessionPortArgs portArgs;
  /* arguments for session */
  int width, height;
  enum AVPixelFormat pixel_format;
  AVRational framerate;
  int fb_cnt;
  int numa_socket;
  int timeout_sec;
  int session_init_retry;

  mtl_handle dev_handle;
  st20p_rx_handle rx_handle;
  MtlSt20pRxRef* rx_ref;
  int zero_copy;

  int64_t frame_counter;
  int ts_mode;
  MtlRxPts pts;
  int latency_stat;
  MtlLatencyStat latency;

#ifdef MTL_GPU_DIRECT_ENABLED
  bool gpu_direct_enabled;
  int gpu_driver_index;
  int gpu_device_index;
  GpuContext gpu_context;
#endif /* MTL_GPU_DIRECT_ENABLED */
} MtlSt20pDemuxerContext;

static int mtl_st20p_read_close(AVFormatContext* ctx) {
  MtlSt20pDemuxerContext* s = ctx->priv_data;

  dbg("%s(%d), start\n", __func__, s->idx);
  if (s->rx_ref) {
    mtl_st20p_rx_ref_close(s->rx_ref);
    s->rx_ref = NULL;
    s->rx_handle = NULL;
    s->dev_handle = NULL;
  }
  // Destroy rx session
  if (s->rx_handle) {
    st20p_rx_free(s->rx_handle);
    s->rx_handle = NULL;
    dbg(ctx, "%s(%d), st20p_rx_free succ\n", __func__, s->idx);
  }

  // Destroy device
  if (s->dev_handle) {
    mtl_instance_put(ctx, s->dev_handle);
    s->dev_handle = NULL;
  }

#ifdef MTL_GPU_DIRECT_ENABLED
  if (s->gpu_direct_enabled) {
    free_gpu_context(&s->gpu_context);
  }
#endif /* MTL_GPU_DIRECT_ENABLED */

  info(ctx, "%s(%d), frame_counter %" PRId64 "\n", __func__, s->idx, s->frame_counter);
  return 0;
}

static int mtl_st20p_read_header(AVFormatContext* ctx) {
  MtlSt20pDemuxerContext* s = ctx->priv_data;
  AVStream* st = NULL;
  enum AVPixelFormat pix_fmt = AV_PIX_FMT_NONE;
  const AVPixFmtDescriptor* pix_fmt_desc = NULL;
  struct st20p_rx_ops ops_rx;
  int ret;
  int img_buf_size;

  dbg(ctx, "%s, start\n", __func__);
  memset(&ops_rx, 0, sizeof(ops_rx));

  ret = mtl_parse_rx_port(ctx, &s->devArgs, &s->portArgs, &ops_rx.port);
  if (ret < 0) {
    err(ctx, "%s, parse rx port fail\n", __func__);
    return AVERROR(EIO);
  }

  ops_rx.flags |= ST20P_RX_FLAG_BLOCK_GET;
  if (s->width <= 0) {
    err(ctx, "%s, invalid width: %d\n", __func__, s->width);
    return AVERROR(EINVAL);
  }
  ops_rx.width = s->width;
  if (s->height <= 0) {
    err(ctx, "%s, invalid height: %d\n", __func__, s->height);
    return AVERROR(EINVAL);
  }
  ops_rx.height = s->height;
  ops_rx.fps = framerate_to_st_fps(s->framerate);
  if (ops_rx.fps == ST_FPS_MAX) {
    err(ctx, "%s, frame rate %0.2f is not supported\n", __func__, av_q2d(s->framerate));
    return AVERROR(EINVAL);
  }
  /* -fps 59.94 parses to 2997/50: the epoch index needs the exact rate */
  s->framerate = mtl_st_fps_rational(ops_rx.fps);
  s->pts = (MtlRxPts)MTL_RX_PTS_INIT;
  /* transport_fmt is hardcode now */
  pix_fmt = s->pixel_format;
  pix_fmt_desc = av_pix_fmt_desc_get(pix_fmt);
  switch (pix_fmt) {
    case AV_PIX_FMT_YUV422P10LE:
      ops_rx.transport_fmt = ST20_FMT_YUV_422_10BIT;
      ops_rx.output_fmt = ST_FRAME_FMT_YUV422PLANAR10LE;
      break;
    case AV_PIX_FMT_Y210LE:
      ops_rx.transport_fmt = ST20_FMT_YUV_422_10BIT;
      ops_rx.output_fmt = ST_FRAME_FMT_Y210;
      break;
    case AV_PIX_FMT_YUV422P12LE:
      ops_rx.transport_fmt = ST20_FMT_YUV_422_12BIT;
      ops_rx.output_fmt = ST_FRAME_FMT_YUV422PLANAR12LE;
      break;
    case AV_PIX_FMT_UYVY422:
      ops_rx.transport_fmt = ST20_FMT_YUV_422_8BIT;
      ops_rx.output_fmt = ST_FRAME_FMT_UYVY;
      break;
    case AV_PIX_FMT_RGB24:
      ops_rx.transport_fmt = ST20_FMT_RGB_8BIT;
      ops_rx.output_fmt = ST_FRAME_FMT_RGB8;
      break;
    case AV_PIX_FMT_YUV444P10LE:
      ops_rx.transport_fmt = ST20_FMT_YUV_444_10BIT;
      ops_rx.output_fmt = ST_FRAME_FMT_YUV444PLANAR10LE;
      break;
    case AV_PIX_FMT_YUV444P12LE:
      ops_rx.transport_fmt = ST20_FMT_YUV_444_12BIT;
      ops_rx.output_fmt = ST_FRAME_FMT_YUV444PLANAR12LE;
      break;
    case AV_PIX_FMT_GBRP10LE:
      ops_rx.transport_fmt = ST20_FMT_RGB_10BIT;
      ops_rx.output_fmt = ST_FRAME_FMT_GBRPLANAR10LE;
      break;
    case AV_PIX_FMT_GBRP12LE:
      ops_rx.transport_fmt = ST20_FMT_RGB_12BIT;
      ops_rx.output_fmt = ST_FRAME_FMT_GBRPLANAR12LE;
      break;
    case AV_PIX_FMT_YUV420P:
      /* MTL-to-MTL passthrough only: YUV420CUSTOM8 receives the raw
       * ST20_FMT_YUV_420_8BIT payload straight as planar I420 with no RFC4175
       * conversion. The wire bytes are NOT a SMPTE ST 2110-20:2022 §6.2.5
       * Table 3 pgroup, so this only round-trips correctly when both peers
       * are MTL endpoints using YUV420CUSTOM8. */
      ops_rx.transport_fmt = ST20_FMT_YUV_420_8BIT;
      ops_rx.output_fmt = ST_FRAME_FMT_YUV420CUSTOM8;
      break;
    default:
      err(ctx, "%s, unsupported pixel format: %s\n", __func__, pix_fmt_desc->name);
      return AVERROR(EINVAL);
  }
  img_buf_size = av_image_get_buffer_size(pix_fmt, s->width, s->height, 1);
  if (img_buf_size < 0) {
    err(ctx, "%s, av_image_get_buffer_size failed with %d\n", __func__, img_buf_size);
    return img_buf_size;
  }
  dbg(ctx, "%s, img_buf_size: %d\n", __func__, img_buf_size);

  /* try to use dma offload */
  ops_rx.flags |= ST20_RX_FLAG_DMA_OFFLOAD;

  st = avformat_new_stream(ctx, NULL);
  if (!st) {
    err(ctx, "%s, avformat_new_stream fail\n", __func__);
    return AVERROR(ENOMEM);
  }

  st->codecpar->codec_type = AVMEDIA_TYPE_VIDEO;
#ifdef MTL_FFMPEG_7_0
  st->codecpar->codec_id = ffifmt(ctx->iformat)->raw_codec_id;
#else
  st->codecpar->codec_id = ctx->iformat->raw_codec_id;
#endif
  st->codecpar->format = pix_fmt;
  st->codecpar->width = s->width;
  st->codecpar->height = s->height;
  avpriv_set_pts_info(st, 64, s->framerate.den, s->framerate.num);
  ctx->packet_size = img_buf_size;
  st->codecpar->bit_rate =
      av_rescale_q(ctx->packet_size, (AVRational){8, 1}, st->time_base);

  mtl_session_numa_socket(s->numa_socket, ST20P_RX_FLAG_FORCE_NUMA, &ops_rx.flags,
                          &ops_rx.socket_id);
  ops_rx.name = "st20p_rx_ffmpeg";
  ops_rx.priv = s;  // Handle of priv_data registered to lib
  ops_rx.device = ST_PLUGIN_DEVICE_AUTO;
  dbg(ctx, "%s, fb_cnt: %d\n", __func__, s->fb_cnt);
  ops_rx.framebuff_cnt = s->fb_cnt;

#ifdef MTL_GPU_DIRECT_ENABLED
  if (s->gpu_direct_enabled) {
    /* print GPU device and driver IDs */
    print_gpu_drivers_and_devices();

    ret = init_gpu_device(&s->gpu_context, s->gpu_driver_index, s->gpu_device_index);
    if (ret < 0) {
      err(ctx, "%s, app gpu initialization failed %d\n", __func__, ret);
      return -ENXIO;
    }
    ops_rx.gpu_context = &s->gpu_context;
    ops_rx.flags |= ST20P_RX_FLAG_USE_GPU_DIRECT_FRAMEBUFFERS;
    s->zero_copy = 0;
  }
#endif /* MTL_GPU_DIRECT_ENABLED */

  // get mtl dev
  s->dev_handle = mtl_dev_get(ctx, &s->devArgs, &s->idx);
  if (!s->dev_handle) {
    err(ctx, "%s, mtl dev get fail\n", __func__);
    mtl_st20p_read_close(ctx);
    return AVERROR(EIO);
  }

  s->rx_handle = st20p_rx_create(s->dev_handle, &ops_rx);
  if (!s->rx_handle) {
    err(ctx, "%s, st20p_rx_create failed\n", __func__);
    mtl_st20p_read_close(ctx);
    return AVERROR(EIO);
  }
  s->rx_ref = mtl_st20p_rx_ref_new(s->dev_handle, s->rx_handle);
  if (!s->rx_ref) {
    mtl_st20p_read_close(ctx);
    return AVERROR(ENOMEM);
  }

  if (s->timeout_sec)
    st20p_rx_set_block_timeout(s->rx_handle, s->timeout_sec * (uint64_t)NS_PER_S);

  img_buf_size = st20p_rx_frame_size(s->rx_handle);
  if (img_buf_size != ctx->packet_size) {
    err(ctx, "%s, frame size mismatch %d:%u\n", __func__, img_buf_size, ctx->packet_size);
    mtl_st20p_read_close(ctx);
    return AVERROR(EIO);
  }

  ret = mtl_start(s->dev_handle);
  if (ret < 0) {
    err(ctx, "%s, mtl start fail %d\n", __func__, ret);
    mtl_st20p_read_close(ctx);
    return AVERROR(EIO);
  }

  info(ctx, "%s(%d), rx handle %p\n", __func__, s->idx, s->rx_handle);
  return 0;
}

static void mtl_st20p_latency_stat(AVFormatContext* ctx, MtlSt20pDemuxerContext* s,
                                   const struct st_frame* frame, uint64_t now_ns) {
  char line[160];

  mtl_latency_stat_add(&s->latency, frame, now_ns);
  if (!mtl_latency_stat_due(&s->latency, now_ns, s->devArgs.stat_period)) return;
  mtl_latency_stat_format(&s->latency, line, sizeof(line));
  info(ctx, "mtl_st20p_rx(%d), %s\n", s->idx, line);
  mtl_latency_stat_reset(&s->latency, now_ns);
}

static int mtl_st20p_read_packet(AVFormatContext* ctx, AVPacket* pkt) {
  MtlSt20pDemuxerContext* s = ctx->priv_data;
  int ret = 0;
  struct st_frame* frame;
  uint64_t now_ns = 0;
  int64_t pts;

  dbg("%s(%d), start\n", __func__, s->idx);

  if (0 == s->frame_counter) {
    /*
     * for unicast scenarios, retries may be necessary
     * if the transmitter is not yet initialized.
     */
    for (int i = 1; i <= s->session_init_retry; i++) {
      frame = st20p_rx_get_frame(s->rx_handle);
      if (frame) break;
      info(ctx, "%s(%d) session initialization retry %d\n", __func__, s->idx, i);
    }
  } else
    frame = st20p_rx_get_frame(s->rx_handle);

  if (!frame) {
    info(ctx, "%s(%d), st20p_rx_get_frame timeout\n", __func__, s->idx);
    return mtl_rx_no_frame(&ctx->interrupt_callback);
  }
  dbg(ctx, "%s(%d), st20p_rx_get_frame: %p\n", __func__, s->idx, frame);
  if (s->latency_stat || (s->ts_mode == MTL_ST20P_RX_TS_EPOCH))
    now_ns = mtl_ptp_read_time(s->dev_handle);
  if (s->latency_stat) mtl_st20p_latency_stat(ctx, s, frame, now_ns);
  if (s->ts_mode == MTL_ST20P_RX_TS_COUNTER)
    pts = s->frame_counter;
  else
    pts = mtl_rx_pts(&s->pts, mtl_frame_epoch_ns(frame, now_ns), s->framerate);
  if (frame->data_size != ctx->packet_size) {
    err(ctx, "%s(%d), unexpected frame size received: %" PRId64 " (%u expected)\n",
        __func__, s->idx, frame->data_size, ctx->packet_size);
    st20p_rx_put_frame(s->rx_handle, frame);
    return AVERROR(EIO);
  }

  if (s->zero_copy) {
    mtl_st20p_rx_ref_hold(s->rx_ref, frame);
    pkt->buf = av_buffer_create(frame->addr[0], ctx->packet_size, mtl_st20p_rx_frame_free,
                                frame, AV_BUFFER_FLAG_READONLY);
    if (!pkt->buf) {
      mtl_st20p_rx_frame_free(frame, NULL);
      return AVERROR(ENOMEM);
    }
    pkt->data = pkt->buf->data;
    pkt->size = ctx->packet_size;
    pkt->pts = pkt->dts = pts;
    s->frame_counter++;
    return 0;
  }

  ret = av_new_packet(pkt, ctx->packet_size);
  if (ret != 0) {
    err(ctx, "%s(%d), av_new_packet failed with %d\n", __func__, s->idx, ret);
    st20p_rx_put_frame(s->rx_handle, frame);
    return ret;
  }

  /* todo: zero copy with external frame mode */
  mtl_memcpy(pkt->data, frame->addr[0], ctx->packet_size);
  st20p_rx_put_frame(s->rx_handle, frame);

  pkt->pts = pkt->dts = pts;
  s->frame_counter++;
  dbg(ctx, "%s(%d), frame counter %" PRId64 "\n", __func__, s->idx, pkt->pts);
  return 0;
}

#define OFFSET(x) offsetof(MtlSt20pDemuxerContext, x)
#define DEC (AV_OPT_FLAG_DECODING_PARAM)
static const AVOption mtl_st20p_rx_options[] = {
    // mtl dev port info
    MTL_RX_DEV_ARGS,
    // mtl rx port info
    MTL_RX_PORT_ARGS,
    // session info
    {"video_size",
     "Video frame size",
     OFFSET(width),
     AV_OPT_TYPE_IMAGE_SIZE,
     {.str = "1920x1080"},
     0,
     0,
     DEC},
    {"pix_fmt",
     "Pixel format for framebuffer",
     OFFSET(pixel_format),
     AV_OPT_TYPE_PIXEL_FMT,
     {.i64 = AV_PIX_FMT_YUV422P10LE},
     -1,
     INT32_MAX,
     DEC},
    /* avoid "Option pixel_format not found." error */
    {"pixel_format",
     "Pixel format for framebuffer",
     OFFSET(pixel_format),
     AV_OPT_TYPE_PIXEL_FMT,
     {.i64 = AV_PIX_FMT_YUV422P10LE},
     -1,
     INT32_MAX,
     DEC},
    {"fps",
     "Video frame rate",
     OFFSET(framerate),
     AV_OPT_TYPE_RATIONAL,
     {.dbl = 59.94},
     0,
     1000,
     DEC},
    {"timeout_s",
     "Frame get timeout in seconds",
     OFFSET(timeout_sec),
     AV_OPT_TYPE_INT,
     {.i64 = 0},
     0,
     60 * 10,
     DEC},
    {"init_retry",
     "Number of retries to the initial read packet",
     OFFSET(session_init_retry),
     AV_OPT_TYPE_INT,
     {.i64 = 5},
     0,
     60,
     DEC},
    {"numa_socket",
     "NUMA socket of the session frames, -1 for the socket of the NIC",
     OFFSET(numa_socket),
     AV_OPT_TYPE_INT,
     {.i64 = -1},
     -1,
     INT_MAX,
     DEC},
    {"fb_cnt",
     "Frame buffer count",
     OFFSET(fb_cnt),
     AV_OPT_TYPE_INT,
     {.i64 = 3},
     3,
     ST20_FB_MAX_COUNT,
     DEC},
    {"ts_mode",
     "pts of a frame: epoch (its epoch index, so a lost frame is a gap) or counter",
     OFFSET(ts_mode),
     AV_OPT_TYPE_INT,
     {.i64 = MTL_ST20P_RX_TS_EPOCH},
     MTL_ST20P_RX_TS_EPOCH,
     MTL_ST20P_RX_TS_COUNTER,
     DEC,
     "ts_mode"},
    {"epoch",
     "the epoch index of the frame timestamp",
     0,
     AV_OPT_TYPE_CONST,
     {.i64 = MTL_ST20P_RX_TS_EPOCH},
     0,
     0,
     DEC,
     "ts_mode"},
    {"counter",
     "the frame count",
     0,
     AV_OPT_TYPE_CONST,
     {.i64 = MTL_ST20P_RX_TS_COUNTER},
     0,
     0,
     DEC,
     "ts_mode"},
    {"zero_copy",
     "give the MTL frame to FFmpeg with no copy, it goes back to MTL when FFmpeg frees "
     "it",
     OFFSET(zero_copy),
     AV_OPT_TYPE_BOOL,
     {.i64 = 0},
     0,
     1,
     DEC},
    {"latency_stat",
     "log the epoch to first packet and the epoch to read latency each stat period",
     OFFSET(latency_stat),
     AV_OPT_TYPE_BOOL,
     {.i64 = 0},
     0,
     1,
     DEC},
#ifdef MTL_GPU_DIRECT_ENABLED
    {"gpu_direct",
     "Store frames in framebuffer directly on GPU",
     OFFSET(gpu_direct_enabled),
     AV_OPT_TYPE_BOOL,
     {.i64 = 0},
     0,
     1,
     DEC},
    {"gpu_driver",
     "Index of the GPU driver",
     OFFSET(gpu_driver_index),
     AV_OPT_TYPE_INT,
     {.i64 = 0},
     0,
     60,
     DEC},
    {"gpu_device",
     "Index of the GPU device",
     OFFSET(gpu_device_index),
     AV_OPT_TYPE_INT,
     {.i64 = 0},
     0,
     60,
     DEC},
#endif /* MTL_GPU_DIRECT_ENABLED */
    {NULL},
};

static const AVClass mtl_st20p_demuxer_class = {
    .class_name = "mtl_st20p demuxer",
    .item_name = av_default_item_name,
    .option = mtl_st20p_rx_options,
    .version = LIBAVUTIL_VERSION_INT,
    .category = AV_CLASS_CATEGORY_DEVICE_INPUT,
};

#ifdef MTL_FFMPEG_7_0
FFInputFormat ff_mtl_st20p_demuxer = {
    .p.name = "mtl_st20p",
    .p.long_name = NULL_IF_CONFIG_SMALL("mtl st20p input device"),
    .priv_data_size = sizeof(MtlSt20pDemuxerContext),
    .read_header = mtl_st20p_read_header,
    .read_packet = mtl_st20p_read_packet,
    .read_close = mtl_st20p_read_close,
    .p.flags = AVFMT_NOFILE,
    .p.extensions = "mtl",
    .raw_codec_id = AV_CODEC_ID_RAWVIDEO,
    .p.priv_class = &mtl_st20p_demuxer_class,
};
#else  // MTL_FFMPEG_7_0
#ifndef MTL_FFMPEG_4_4
const AVInputFormat ff_mtl_st20p_demuxer =
#else
AVInputFormat ff_mtl_st20p_demuxer =
#endif
    {
        .name = "mtl_st20p",
        .long_name = NULL_IF_CONFIG_SMALL("mtl st20p input device"),
        .priv_data_size = sizeof(MtlSt20pDemuxerContext),
        .read_header = mtl_st20p_read_header,
        .read_packet = mtl_st20p_read_packet,
        .read_close = mtl_st20p_read_close,
        .flags = AVFMT_NOFILE,
        .extensions = "mtl",
        .raw_codec_id = AV_CODEC_ID_RAWVIDEO,
        .priv_class = &mtl_st20p_demuxer_class,
};
#endif  // MTL_FFMPEG_7_0
