/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 */

/* Receive the video of TxVideoSessionSample in a thread, and say each second how it is,
 * until Ctrl-C.
 *
 *   RxVideoSessionSample [ports]
 */

#include <mtl/experimental/mtl_session.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <unistd.h>

static mtl_session_handle rx;
static volatile sig_atomic_t stopped;

static void on_signal(int signal) {
  (void)signal;
  stopped = 1;
  mtl_session_stop(rx);
}

static void* receive(void* arg) {
  struct mtl_frame* frame;
  int ret;

  (void)arg;
  while ((ret = mtl_frame_acquire(rx, &frame, MTL_FOREVER)) == 0) {
    /* your work with frame->addr[0] and its frame->data_size bytes */
    mtl_frame_release(frame);
  }
  if (ret != -ECANCELED) fprintf(stderr, "%s\n", mtl_last_error());
  return ret == -ECANCELED ? NULL : &rx;
}

static void watch(void) {
  static struct mtl_session_status status; /* all 0 at the start */

  while (!stopped) {
    sleep(1); /* a signal ends it */
    int problems = mtl_session_check(rx, &status, sizeof(status));
    printf("%s%s\n", problems ? "PROBLEM: " : "", status.text);
    if (problems & MTL_PROBLEM_FAILED) return;
  }
}

int main(int argc, char** argv) {
  struct mtl_session_config config =
      mtl_session_config_of(MTL_SESSION_RX, MTL_SESSION_VIDEO);
  config.leg[0].ip = "239.168.85.20";
  config.video.width = 1920;
  config.video.height = 1080;
  config.video.fps = mtl_rate_of(50, 1);

  mtl_handle mt;
  pthread_t thread;
  int ret = mtl_open(argc > 1 ? argv[1] : "kernel:lo", &mt);
  if (ret == 0) ret = mtl_session_create(mt, &config, &rx);
  if (ret < 0) fprintf(stderr, "%s\n", mtl_last_error());
  if (ret == 0) {
    (void)signal(SIGINT, on_signal);
    (void)signal(SIGTERM, on_signal);
    ret = -pthread_create(&thread, NULL, receive, NULL);
  }
  if (ret == 0) {
    watch();
    void* failed;
    pthread_join(thread, &failed);
    if (failed) ret = -EIO;
  }
  mtl_session_free(rx);
  mtl_close(mt);
  return ret < 0;
}
