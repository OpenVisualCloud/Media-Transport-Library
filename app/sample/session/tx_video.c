/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 */

/* Send 1080p50 video, a grey picture that gets brighter, until Ctrl-C.
 *
 *   TxVideoSessionSample [ports]
 */

#include <inttypes.h>
#include <mtl/experimental/mtl_session.h>
#include <signal.h>
#include <stdio.h>

static mtl_session_handle tx;

static void on_signal(int signal) {
  (void)signal;
  mtl_session_stop(tx);
}

static void draw(struct mtl_frame* frame, unsigned int number) {
  for (int plane = 0; plane < 3; plane++) {
    uint16_t* p = (uint16_t*)frame->addr[plane];
    size_t values = frame->linesize[plane] / 2 * frame->lines[plane];
    for (size_t i = 0; i < values; i++) p[i] = plane ? 512 : 64 + number % 800;
  }
}

static int send_video(void) {
  struct mtl_frame* frame;
  int ret;

  for (unsigned int number = 0;; number++) {
    ret = mtl_frame_acquire(tx, &frame, MTL_FOREVER);
    if (ret == -ECANCELED) break; /* Ctrl-C */
    if (ret < 0) return ret;
    if (frame->cause) printf("a frame: %s\n", mtl_cause_text(frame->cause));
    draw(frame, number);
    ret = mtl_frame_submit(tx, frame, 0);
    mtl_frame_release(frame); /* now it leaves */
    if (ret < 0) return ret;
  }
  return mtl_session_drain(tx, MTL_MS(1500)); /* the last frames too */
}

static void report(void) {
  static struct mtl_session_status status; /* all 0 at the start */
  if (mtl_session_check(tx, &status, sizeof(status)) >= 0)
    printf("%" PRIu64 " frames sent\n", status.frames_ok);
}

int main(int argc, char** argv) {
  struct mtl_session_config config =
      mtl_session_config_of(MTL_SESSION_TX, MTL_SESSION_VIDEO);
  config.leg[0].ip = "239.168.85.20";
  config.video.width = 1920;
  config.video.height = 1080;
  config.video.fps = mtl_rate_of(50, 1);

  mtl_handle mt;
  int ret = mtl_open(argc > 1 ? argv[1] : "kernel:lo", &mt);
  if (ret == 0) ret = mtl_session_create(mt, &config, &tx);
  if (ret == 0) {
    (void)signal(SIGINT, on_signal);
    (void)signal(SIGTERM, on_signal);
    printf("1920x1080 at 50 frames/s to %s, until Ctrl-C\n", config.leg[0].ip);
    ret = send_video();
    report();
  }
  if (ret < 0) fprintf(stderr, "%s\n", mtl_last_error());
  mtl_session_free(tx);
  mtl_close(mt);
  return ret < 0;
}
