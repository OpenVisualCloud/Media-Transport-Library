/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2022 Intel Corporation
 */

/* The command line and the test pictures of app/perf and of the DMA sample. */

#include "sample_util.h"

#include <getopt.h>

enum sample_args_cmd {
  SAMPLE_ARG_P_PORT = 0x100, /* start from end of ascii */
  SAMPLE_ARG_P_SIP,
  SAMPLE_ARG_DMA_PORT,
  SAMPLE_ARG_LOG_LEVEL,
  SAMPLE_ARG_LCORES,
  SAMPLE_ARG_PERF_FRAMES,
  SAMPLE_ARG_PERF_FB_CNT,
};

static struct option sample_args_options[] = {
    {"p_port", required_argument, 0, SAMPLE_ARG_P_PORT},
    {"p_sip", required_argument, 0, SAMPLE_ARG_P_SIP},
    {"dma_port", required_argument, 0, SAMPLE_ARG_DMA_PORT},
    {"log_level", required_argument, 0, SAMPLE_ARG_LOG_LEVEL},
    {"lcores", required_argument, 0, SAMPLE_ARG_LCORES},
    {"perf_frames", required_argument, 0, SAMPLE_ARG_PERF_FRAMES},
    {"perf_fb_cnt", required_argument, 0, SAMPLE_ARG_PERF_FB_CNT},
    {0, 0, 0, 0}};

static int _sample_parse_args(struct st_sample_context* ctx, int argc, char** argv) {
  int cmd = -1, optIdx = 0;
  struct mtl_init_params* p = &ctx->param;

  while (1) {
    cmd = getopt_long_only(argc, argv, "hv", sample_args_options, &optIdx);
    if (cmd == -1) break;
    dbg("%s, cmd %d %s\n", __func__, cmd, optarg);

    switch (cmd) {
      case SAMPLE_ARG_P_PORT:
        snprintf(p->port[MTL_PORT_P], sizeof(p->port[MTL_PORT_P]), "%s", optarg);
        p->num_ports++;
        break;
      case SAMPLE_ARG_P_SIP:
        inet_pton(AF_INET, optarg, mtl_p_sip_addr(p));
        break;
      case SAMPLE_ARG_DMA_PORT:
        snprintf(p->dma_dev_port[0], sizeof(p->dma_dev_port[0]), "%s", optarg);
        p->num_dma_dev_port = 1;
        break;
      case SAMPLE_ARG_LOG_LEVEL:
        if (!strcmp(optarg, "debug"))
          p->log_level = MTL_LOG_LEVEL_DEBUG;
        else if (!strcmp(optarg, "info"))
          p->log_level = MTL_LOG_LEVEL_INFO;
        else if (!strcmp(optarg, "notice"))
          p->log_level = MTL_LOG_LEVEL_NOTICE;
        else if (!strcmp(optarg, "warning"))
          p->log_level = MTL_LOG_LEVEL_WARNING;
        else if (!strcmp(optarg, "error"))
          p->log_level = MTL_LOG_LEVEL_ERR;
        else
          err("%s, unknow log level %s\n", __func__, optarg);
        break;
      case SAMPLE_ARG_LCORES:
        p->lcores = optarg;
        break;
      case SAMPLE_ARG_PERF_FRAMES:
        ctx->perf_frames = atoi(optarg);
        break;
      case SAMPLE_ARG_PERF_FB_CNT:
        ctx->perf_fb_cnt = atoi(optarg);
        break;
      default:
        break;
    }
  };

  return 0;
}

static struct st_sample_context* g_sample_ctx;
static void sample_sig_handler(int signo) {
  struct st_sample_context* ctx = g_sample_ctx;
  info("%s, signal %d\n", __func__, signo);

  switch (signo) {
    case SIGINT: /* Interrupt from keyboard */
      ctx->exit = true;
      if (ctx->st) mtl_abort(ctx->st);
      break;
  }

  return;
}

static int sample_parse_args(struct st_sample_context* ctx, int argc, char** argv) {
  struct mtl_init_params* p = &ctx->param;

  g_sample_ctx = ctx;
  signal(SIGINT, sample_sig_handler);

  p->flags |= MTL_FLAG_BIND_NUMA;    /* default bind to numa */
  p->log_level = MTL_LOG_LEVEL_INFO; /* default to info */
  snprintf(p->port[MTL_PORT_P], MTL_PORT_MAX_LEN, "%s", "0000:af:01.1");
  inet_pton(AF_INET, "192.168.85.60", mtl_p_sip_addr(p));
  snprintf(p->dma_dev_port[0], MTL_PORT_MAX_LEN, "%s", "0000:80:04.0");

  /* default 60 frames on 3 fb */
  ctx->perf_frames = 60;
  ctx->perf_fb_cnt = 3;

  _sample_parse_args(ctx, argc, argv);

  /* always enable 1 port */
  if (!p->num_ports) p->num_ports = 1;
  p->pmd[MTL_PORT_P] = mtl_pmd_by_port_name(p->port[MTL_PORT_P]);

  return 0;
}

int tx_sample_parse_args(struct st_sample_context* ctx, int argc, char** argv) {
  sample_parse_args(ctx, argc, argv);
  ctx->param.tx_queues_cnt[MTL_PORT_P] = 1;
  return 0;
};

int dma_sample_parse_args(struct st_sample_context* ctx, int argc, char** argv) {
  /* init sample(st) dev */
  sample_parse_args(ctx, argc, argv);
  /* enable dma port */
  ctx->param.num_dma_dev_port = 1;
  return 0;
};

void fill_rfc4175_422_10_pg2_data(struct st20_rfc4175_422_10_pg2_be* data, int w, int h) {
  int pg_size = w * h / 2;
  uint16_t cb, y0, cr, y1; /* 10 bit */

  y0 = 0x111;

  cb = 0x222;
  cr = 0x333;
  y1 = y0 + 1;

  for (int pg = 0; pg < pg_size; pg++) {
    data->Cb00 = cb >> 2;
    data->Cb00_ = cb;
    data->Y00 = y0 >> 4;
    data->Y00_ = y0;
    data->Cr00 = cr >> 6;
    data->Cr00_ = cr;
    data->Y01 = y1 >> 8;
    data->Y01_ = y1;
    data++;

    cb++;
    y0 += 2;
    cr++;
    y1 += 2;
  }
}

void fill_rfc4175_422_12_pg2_data(struct st20_rfc4175_422_12_pg2_be* data, int w, int h) {
  int pg_size = w * h / 2;
  uint16_t cb, y0, cr, y1; /* 12 bit */

  y0 = 0x111;

  cb = 0x222;
  cr = 0x333;
  y1 = y0 + 1;

  for (int pg = 0; pg < pg_size; pg++) {
    data->Cb00 = cb >> 4;
    data->Cb00_ = cb;
    data->Y00 = y0 >> 8;
    data->Y00_ = y0;
    data->Cr00 = cr >> 4;
    data->Cr00_ = cr;
    data->Y01 = y1 >> 8;
    data->Y01_ = y1;
    data++;

    cb++;
    y0 += 2;
    cr++;
    y1 += 2;
  }
}
