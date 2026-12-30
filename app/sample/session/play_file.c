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

#define FPS ST_FPS_P25

static volatile sig_atomic_t stopped;

static void on_signal(int signal) {
  (void)signal;
  stopped = 1;
}

static int fail(const char* what) {
  fprintf(stderr, "%s: %s\n", what, mtl_last_error());
  return 1;
}

static int play(mtl_handle mt, mtl_session_handle tx, FILE* file) {
  /* 100 ms to read the first pictures */
  uint64_t first = st_frame_index_at(FPS, mtl_ptp_read_time(mt) + MTL_MS(100));
  uint64_t n = 0;

  while (!stopped) {
    struct mtl_frame* frame;
    int ret = mtl_frame_acquire(tx, &frame, MTL_MS(100));
    if (ret == -ETIMEDOUT) continue;
    if (ret < 0) return fail("acquire");

    if (frame->cause == MTL_CAUSE_LATE) /* what became of it the last time */
      printf("picture %" PRIu64 " was %.1f ms late\n", frame->media_index - first,
             -frame->margin_ns / 1e6);

    /* the planes follow each other, as in the file */
    if (fread(frame->addr[0], 1, frame->data_size, file) != frame->data_size) {
      mtl_frame_release(frame); /* the end of the file: it is not sent */
      break;
    }
    ret = mtl_frame_submit(tx, frame, st_frame_media_time(FPS, first + n));
    mtl_frame_release(frame);
    if (ret < 0) return fail("submit");
    n++;
  }
  printf("%" PRIu64 " pictures played\n", n);
  return 0;
}

int main(int argc, char** argv) {
  FILE* file = argc > 1 ? fopen(argv[1], "rb") : NULL;
  if (!file) {
    fprintf(stderr, "Usage: %s <file> [ports]\n", argv[0]);
    return 1;
  }
  (void)signal(SIGINT, on_signal);
  (void)signal(SIGTERM, on_signal);

  mtl_handle mt;
  mtl_session_handle tx = NULL;
  int ret = 1;
  if (mtl_open(argc > 2 ? argv[2] : "kernel:lo", &mt) < 0) {
    fclose(file);
    return fail("open");
  }

  struct mtl_session_config config = {
      .size = sizeof(config),
      .dir = MTL_SESSION_TX,
      .media = MTL_SESSION_VIDEO,
      .name = "play_file",
      .leg[0] = {.ip = "239.168.85.30", .udp_port = 20000},
      .video = {.width = 640, .height = 360, .fps = FPS},
  };
  if (mtl_session_create(mt, &config, &tx) < 0)
    fail("create");
  else
    ret = play(mt, tx, file);

  if (tx) mtl_session_free(tx, MTL_MS(1000)); /* waits until the last picture has left */
  mtl_close(mt);
  fclose(file);
  return ret;
}
