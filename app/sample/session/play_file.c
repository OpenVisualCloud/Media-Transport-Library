/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 */

/* Play a file of raw pictures once, each at its time: 640x360, 25 per second, planar
 * 4:2:2 with 10 bit (yuv422p10le).
 *
 *   PlayFileSessionSample <file> [ports]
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

static int fail(const char* what) {
  fprintf(stderr, "%s: %s\n", what, mtl_last_error());
  return 1;
}

static int play(mtl_handle mt, struct mtl_rate fps, FILE* file) {
  /* 100 ms to read the first pictures */
  uint64_t first = mtl_index_at(fps, mtl_ptp_read_time(mt) + MTL_MS(100));
  uint64_t n = 0;
  int ret;

  while (1) {
    struct mtl_frame* frame;
    ret = mtl_frame_acquire(tx, &frame, MTL_FOREVER);
    if (ret == -ECANCELED) break; /* Ctrl-C */
    if (ret < 0) return fail("acquire");

    if (frame->cause) /* what became of it the last time */
      printf("picture %" PRIu64 ": %s\n", frame->media_index - first,
             mtl_cause_text(frame->cause));

    /* the planes follow each other, as in the file */
    if (fread(frame->addr[0], 1, frame->data_size, file) != frame->data_size) {
      mtl_frame_release(frame); /* it is not sent */
      if (ferror(file)) {
        perror("read");
        return 1;
      }
      break; /* the end of the file */
    }
    ret = mtl_frame_submit(tx, frame, mtl_media_time(fps, first + n));
    mtl_frame_release(frame);
    if (ret < 0) return fail("submit");
    n++;
  }
  if (mtl_session_drain(tx, MTL_MS(1500)) < 0) return fail("drain");

  struct mtl_session_status status; /* it knows of the last pictures too */
  if (mtl_session_check(tx, &status, sizeof(status)) < 0) return fail("check");
  printf("%" PRIu64 " pictures played, %" PRIu64 " not sent\n",
         status.frames_total - status.frames_bad, status.frames_bad);
  return 0;
}

int main(int argc, char** argv) {
  FILE* file = argc > 1 ? fopen(argv[1], "rb") : NULL;
  if (!file) {
    fprintf(stderr, "Usage: %s <file> [ports]\n", argv[0]);
    return 1;
  }

  mtl_handle mt;
  int ret = 1;
  if (mtl_open(argc > 2 ? argv[2] : "kernel:lo", &mt) < 0) {
    (void)fclose(file);
    return fail("open");
  }

  struct mtl_session_config config =
      mtl_session_config_of(MTL_SESSION_TX, MTL_SESSION_VIDEO);
  config.leg[0].ip = "239.168.85.30";
  config.video.width = 640;
  config.video.height = 360;
  config.video.fps = mtl_rate_of(25, 1);
  if (mtl_session_create(mt, &config, &tx) < 0) {
    fail("create");
  } else {
    (void)signal(SIGINT, on_signal);
    (void)signal(SIGTERM, on_signal);
    printf("%s to %s\n", argv[1], config.leg[0].ip);
    ret = play(mt, config.video.fps, file);
  }

  mtl_session_free(tx);
  mtl_close(mt);
  (void)fclose(file); /* it was only read */
  return ret;
}
