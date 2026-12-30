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

static volatile sig_atomic_t stopped;

static void on_signal(int signal) {
  (void)signal;
  stopped = 1;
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
static int forward(mtl_session_handle rx, mtl_session_handle tx, uint64_t* skipped) {
  struct mtl_frame *in, *out;
  int ret = mtl_frame_acquire(rx, &in, MTL_MS(100));
  if (ret == -ETIMEDOUT) return 0;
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
  (void)signal(SIGINT, on_signal);
  (void)signal(SIGTERM, on_signal);

  mtl_handle mt;
  if (mtl_open(argc > 1 ? argv[1] : "kernel:lo", &mt) < 0) return fail("open");

  struct mtl_session_config config = {
      .size = sizeof(config),
      .dir = MTL_SESSION_RX,
      .media = MTL_SESSION_VIDEO,
      .name = "forward",
      .leg[0] = {.ip = "239.168.85.20", .udp_port = 20000},
      .video = {.width = 1920, .height = 1080, .fps = ST_FPS_P50},
  };
  mtl_session_handle rx = NULL, tx = NULL;
  int ret = mtl_session_create(mt, &config, &rx);
  if (ret == 0) {
    config.dir = MTL_SESSION_TX;
    config.delay_ns = MTL_DELAY_ANY; /* the media time is over: send at once */
    strcpy(config.leg[0].ip, "239.168.85.21");
    ret = mtl_session_create(mt, &config, &tx);
  }

  uint64_t skipped = 0;
  while (ret == 0 && !stopped) ret = forward(rx, tx, &skipped);
  if (ret < 0) fail("forward");

  struct mtl_session_status status;
  if (tx && mtl_session_get_status(tx, &status, sizeof(status)) == 0)
    printf("%" PRIu64 " frames sent on, %" PRIu64 " skipped\n", status.frames_ok,
           skipped);
  if (tx) mtl_session_free(tx, MTL_MS(1000));
  if (rx) mtl_session_free(rx, 0);
  mtl_close(mt);
  return ret < 0;
}
