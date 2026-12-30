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

static volatile sig_atomic_t stopped;

static void on_signal(int signal) {
  (void)signal;
  stopped = 1;
}

static int fail(const char* what) {
  fprintf(stderr, "%s: %s\n", what, mtl_last_error());
  return 1;
}

static int record(mtl_session_handle rx, FILE* file) {
  uint64_t n = 0;
  uint64_t next = 0; /* the number that the next picture should have */

  while (!stopped) {
    struct mtl_frame* frame;
    int ret = mtl_frame_acquire(rx, &frame, MTL_MS(1000));
    if (ret == -ETIMEDOUT) {
      if (n) break; /* the end of the stream */
      continue;     /* it has not begun */
    }
    if (ret < 0) return fail("acquire");

    if (n && frame->media_index != next)
      printf("%" PRId64 " pictures are missing before number %" PRIu64 "\n",
             (int64_t)(frame->media_index - next), n);
    next = frame->media_index + 1;

    size_t done = fwrite(frame->addr[0], 1, frame->data_size, file);
    size_t size = frame->data_size;
    mtl_frame_release(frame);
    if (done != size) {
      perror("write");
      return 1;
    }
    n++;
  }
  printf("%" PRIu64 " pictures recorded\n", n);
  return 0;
}

int main(int argc, char** argv) {
  FILE* file = argc > 1 ? fopen(argv[1], "wb") : NULL;
  if (!file) {
    fprintf(stderr, "Usage: %s <file> [ports]\n", argv[0]);
    return 1;
  }
  (void)signal(SIGINT, on_signal);
  (void)signal(SIGTERM, on_signal);

  mtl_handle mt;
  mtl_session_handle rx = NULL;
  int ret = 1;
  if (mtl_open(argc > 2 ? argv[2] : "kernel:lo", &mt) < 0) {
    fclose(file);
    return fail("open");
  }

  struct mtl_session_config config = {
      .size = sizeof(config),
      .dir = MTL_SESSION_RX,
      .media = MTL_SESSION_VIDEO,
      .name = "record_file",
      .leg[0] = {.ip = "239.168.85.30", .udp_port = 20000},
      .video = {.width = 640, .height = 360, .fps = ST_FPS_P25},
      .frame_count = 8, /* the disk may be slow for 7 frame times */
  };
  if (mtl_session_create(mt, &config, &rx) < 0)
    fail("create");
  else
    ret = record(rx, file);

  if (rx) mtl_session_free(rx, 0);
  mtl_close(mt);
  if (fclose(file)) ret = 1;
  return ret;
}
