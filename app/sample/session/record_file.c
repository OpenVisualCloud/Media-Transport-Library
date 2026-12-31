/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 */

/* Record the pictures of PlayFileSessionSample until none comes for a second, and say
 * which ones are missing.
 *
 *   RecordFileSessionSample <file> [ports]
 */

#include <inttypes.h>
#include <mtl/experimental/mtl_session.h>
#include <signal.h>
#include <stdio.h>

static mtl_session_handle rx;

static void on_signal(int signal) {
  (void)signal;
  mtl_session_stop(rx);
}

static int fail(const char* what) {
  fprintf(stderr, "%s: %s\n", what, mtl_last_error());
  return 1;
}

static int record(FILE* file) {
  uint64_t n = 0;

  while (1) {
    struct mtl_frame* frame;
    int ret = mtl_frame_acquire(rx, &frame, MTL_MS(1000));
    if (ret == -ECANCELED) break; /* Ctrl-C */
    if (ret == -ETIMEDOUT) {
      if (n) break; /* the end of the stream */
      continue;     /* it has not begun */
    }
    if (ret < 0) return fail("acquire");

    if (frame->missing_before)
      printf("%" PRIu64 " pictures are missing before number %" PRIu64 "\n",
             frame->missing_before, n);
    size_t size = frame->data_size;
    size_t done = fwrite(frame->addr[0], 1, size, file);
    mtl_frame_release(frame);
    if (done != size) {
      perror("write");
      return 1;
    }
    n++;
  }
  printf("%" PRIu64 " pictures recorded\n", n);

  /* no picture came after the last ones to tell that they are missing */
  struct mtl_session_status status;
  memset(&status, 0, sizeof(status));
  if (mtl_session_check(rx, &status, sizeof(status)) >= 0 && status.frames_bad)
    printf("%" PRIu64 " pictures are missing in all\n", status.frames_bad);
  return 0;
}

int main(int argc, char** argv) {
  FILE* file = argc > 1 ? fopen(argv[1], "wb") : NULL;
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
      mtl_session_config_of(MTL_SESSION_RX, MTL_SESSION_VIDEO);
  config.leg[0].ip = "239.168.85.30";
  config.video.width = 640;
  config.video.height = 360;
  config.video.fps = mtl_rate_of(25, 1);
  config.frame_count = 8; /* the disk may be slow for 7 frame times */
  if (mtl_session_create(mt, &config, &rx) < 0) {
    fail("create");
  } else {
    (void)signal(SIGINT, on_signal);
    (void)signal(SIGTERM, on_signal);
    printf("%s to %s\n", config.leg[0].ip, argv[1]);
    ret = record(file);
  }

  mtl_session_free(rx);
  mtl_close(mt);
  if (fclose(file)) { /* the disk can be full */
    perror("close");
    ret = 1;
  }
  return ret;
}
