/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 */

/* Receive the video of TxVideoSessionSample, draw a white square into it, and send it to
 * another address, with the media time that it had.
 *
 *   ForwardSessionSample [ports]
 */

#include <inttypes.h>
#include <mtl/experimental/mtl_session.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>

static mtl_session_handle rx, tx;

static void on_signal(int signal) {
  (void)signal;
  mtl_session_stop(rx);
  mtl_session_stop(tx);
}

static int fail(const char* what) {
  fprintf(stderr, "%s: %s\n", what, mtl_last_error());
  return 1;
}

static void draw_square(struct mtl_frame* frame) {
  for (int y = 100; y < 200; y++) {
    uint16_t* line = (uint16_t*)((char*)frame->addr[0] + y * frame->linesize[0]);
    for (int x = 100; x < 200; x++) line[x] = 940;
  }
}

/* One frame. A frame goes back to the session that it came from, so copy it. */
static int forward(uint64_t* skipped) {
  struct mtl_frame *in, *out;
  int ret = mtl_frame_acquire(rx, &in, MTL_FOREVER);
  if (ret < 0) return ret;

  ret = mtl_frame_acquire(tx, &out, 0);
  if (ret == 0) {
    memcpy(out->addr[0], in->addr[0], in->data_size);
    draw_square(out);
    ret = mtl_frame_submit(tx, out, in->media_time);
    mtl_frame_release(out);
  } else if (ret == -ETIMEDOUT) {
    (*skipped)++; /* the output is behind: do not stop the input */
    ret = 0;
  }
  mtl_frame_release(in);
  return ret;
}

int main(int argc, char** argv) {
  mtl_handle mt;
  if (mtl_open(argc > 1 ? argv[1] : "kernel:lo", &mt) < 0) return fail("open");

  struct mtl_session_config config =
      mtl_session_config_of(MTL_SESSION_RX, MTL_SESSION_VIDEO);
  config.leg[0].ip = "239.168.85.20";
  config.video.width = 1920;
  config.video.height = 1080;
  config.video.fps = mtl_rate_of(50, 1);
  int ret = mtl_session_create(mt, &config, &rx);
  if (ret == 0) {
    config.dir = MTL_SESSION_TX;
    config.delay_ns = MTL_DELAY_ANY; /* the media time is over: send at once */
    config.leg[0].ip = "239.168.85.21";
    ret = mtl_session_create(mt, &config, &tx);
    if (ret == 0) printf("239.168.85.20 to %s, until Ctrl-C\n", config.leg[0].ip);
  }

  uint64_t skipped = 0;
  if (ret == 0) {
    (void)signal(SIGINT, on_signal);
    (void)signal(SIGTERM, on_signal);
  }
  while (ret == 0) ret = forward(&skipped);
  if (ret == -ECANCELED) ret = mtl_session_drain(tx, MTL_MS(1500)); /* Ctrl-C */
  if (ret < 0) fail("forward");

  static struct mtl_session_status status; /* all 0 at the start */
  if (mtl_session_check(tx, &status, sizeof(status)) >= 0)
    printf("%" PRIu64 " frames sent on, %" PRIu64 " skipped\n", status.frames_ok,
           skipped);
  mtl_session_free(tx);
  mtl_session_free(rx);
  mtl_close(mt);
  return ret < 0;
}
