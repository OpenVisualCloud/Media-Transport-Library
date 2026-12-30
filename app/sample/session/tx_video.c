/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 */

/* Send 1080p50 video: a grey picture that gets brighter.
 *
 *   TxVideoSessionSample [ports]
 *
 * With two ports it sends each packet on both (ST 2022-7). Ctrl-C ends it.
 */

#include <mtl/experimental/mtl_session.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>

static volatile sig_atomic_t stopped;

static void on_signal(int signal) {
  (void)signal;
  stopped = 1;
}

static int fail(const char* what) {
  fprintf(stderr, "%s: %s\n", what, mtl_last_error());
  return 1;
}

/* Grey, and a little brighter with each frame. */
static void draw(struct mtl_frame* frame, uint32_t number) {
  for (int plane = 0; plane < 3; plane++) {
    uint16_t* p = frame->addr[plane];
    size_t values = frame->linesize[plane] / 2 * 1080;
    for (size_t i = 0; i < values; i++) p[i] = plane ? 512 : 64 + number % 800;
  }
}

int main(int argc, char** argv) {
  (void)signal(SIGINT, on_signal);
  (void)signal(SIGTERM, on_signal);

  const char* ports = argc > 1 ? argv[1] : "kernel:lo";
  mtl_handle mt;
  if (mtl_open(ports, &mt) < 0) return fail("open");

  struct mtl_session_config config = {
      .size = sizeof(config),
      .dir = MTL_SESSION_TX,
      .media = MTL_SESSION_VIDEO,
      .name = "tx_sample",
      .leg[0] = {.ip = "239.168.85.20", .udp_port = 20000},
      .video = {.width = 1920,
                .height = 1080,
                .fps = ST_FPS_P50,
                .frame_fmt = ST_FRAME_FMT_YUV422PLANAR10LE,
                .wire_fmt = ST20_FMT_YUV_422_10BIT},
  };
  if (strchr(ports, ','))
    config.leg[1] = (struct mtl_session_leg){.ip = "239.168.86.20", .udp_port = 20000};

  mtl_session_handle tx;
  if (mtl_session_create(mt, &config, &tx) < 0) {
    fail("create");
    mtl_close(mt);
    return 1;
  }

  int ret = 0;
  uint32_t number = 0;
  while (!stopped) {
    struct mtl_frame* frame;
    ret = mtl_frame_acquire(tx, &frame, MTL_MS(100));
    if (ret == -ETIMEDOUT) continue; /* all frames wait, for example for a link */
    if (ret < 0) {
      fail("acquire");
      break;
    }
    draw(frame, number);
    if (mtl_frame_submit(tx, frame, 0) < 0)
      fail("submit");
    else
      number++;
    mtl_frame_release(frame); /* now it leaves */
  }

  printf("%u frames submitted\n", number);
  mtl_session_free(tx, MTL_MS(1000)); /* sends what is queued */
  mtl_close(mt);
  return ret == -EIO;
}
