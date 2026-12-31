/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 */

/* Receive video and audio of LiveTxSessionSample in one thread with poll(), and say when
 * a problem comes or goes, until Ctrl-C. Other descriptors of your program fit into the
 * same poll().
 *
 *   RxPollSessionSample [ports]
 */

#include <mtl/experimental/mtl_session.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <sys/eventfd.h>
#include <unistd.h>

enum { VIDEO, AUDIO, STREAMS };

static mtl_session_handle rx[STREAMS];

static void on_signal(int signal) {
  (void)signal;
  for (int i = 0; i < STREAMS; i++) mtl_session_stop(rx[i]); /* it writes wake_fd too */
}

/* All frames that are there. -ETIMEDOUT: there are no more. */
static int take_frames(mtl_session_handle session) {
  struct mtl_frame* frame;
  int ret;

  while ((ret = mtl_frame_acquire(session, &frame, 0)) == 0) {
    /* your work with the frame */
    mtl_frame_release(frame);
  }
  return ret;
}

static void say_problems(int stream) {
  static struct mtl_session_status status[STREAMS]; /* all 0 at the start */
  static int last[STREAMS];
  int problems = mtl_session_check(rx[stream], &status[stream], sizeof(status[stream]));

  if (problems != last[stream])
    printf("%s: %s\n", stream == VIDEO ? "video" : "audio", status[stream].text);
  last[stream] = problems;
}

static int receive(int wake_fd) {
  struct pollfd fd = {wake_fd, POLLIN, 0};
  eventfd_t news;

  while (1) {
    if (poll(&fd, 1, -1) < 0) continue; /* a signal */
    eventfd_read(wake_fd, &news);       /* first this, then all frames */
    for (int i = 0; i < STREAMS; i++) {
      int ret = take_frames(rx[i]);
      if (ret == -ECANCELED) return 0; /* Ctrl-C */
      if (ret != -ETIMEDOUT) return ret;
      say_problems(i);
    }
  }
}

int main(int argc, char** argv) {
  int wake_fd = eventfd(0, EFD_NONBLOCK);
  if (wake_fd < 0) {
    perror("eventfd");
    return 1;
  }
  struct mtl_session_config config[STREAMS] = {
      mtl_session_config_of(MTL_SESSION_RX, MTL_SESSION_VIDEO),
      mtl_session_config_of(MTL_SESSION_RX, MTL_SESSION_AUDIO),
  };
  config[VIDEO].leg[0].ip = "239.168.85.40";
  config[VIDEO].video.width = 640;
  config[VIDEO].video.height = 360;
  config[VIDEO].video.fps = mtl_rate_of(25, 1);
  config[AUDIO].leg[0].ip = "239.168.85.41";
  config[AUDIO].audio.fmt = MTL_AUDIO_PCM16;
  config[AUDIO].audio.channels = 2;

  mtl_handle mt;
  int ret = mtl_open(argc > 1 ? argv[1] : "kernel:lo", &mt);
  for (int i = 0; i < STREAMS && ret == 0; i++) {
    config[i].wake_fd = wake_fd; /* one for both */
    ret = mtl_session_create(mt, &config[i], &rx[i]);
  }
  if (ret == 0) {
    (void)signal(SIGINT, on_signal);
    (void)signal(SIGTERM, on_signal);
    ret = receive(wake_fd);
  }
  if (ret < 0) fprintf(stderr, "%s\n", mtl_last_error());
  for (int i = 0; i < STREAMS; i++) mtl_session_free(rx[i]);
  mtl_close(mt);
  close(wake_fd);
  return ret < 0;
}
