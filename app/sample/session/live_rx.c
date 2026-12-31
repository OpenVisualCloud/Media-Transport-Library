/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 */

/* Receive video, audio and ANC of LiveTxSessionSample in one thread, and print how far
 * the flash, the sound and the text of each second are apart.
 *
 *   LiveRxSessionSample [ports]
 */

#include <inttypes.h>
#include <mtl/experimental/mtl_session.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/eventfd.h>
#include <unistd.h>

enum { VIDEO, AUDIO, ANC, STREAMS };

static mtl_session_handle rx[STREAMS];

static void on_signal(int signal) {
  (void)signal;
  for (int i = 0; i < STREAMS; i++) mtl_session_stop(rx[i]); /* it writes wake_fd too */
}

/* The media time of the flash, the first sound or the text. 0: it is not in the frame. */
static uint64_t find_event(int stream, const struct mtl_frame* frame) {
  if (stream == VIDEO)
    return *(const uint16_t*)frame->addr[0] > 500 ? frame->media_time : 0;
  if (stream == ANC)
    return frame->data_size >= 5 && !memcmp(frame->addr[0], "flash", 5)
               ? frame->media_time
               : 0;
  const int16_t* p = (const int16_t*)frame->addr[0];
  static bool sound; /* it goes on from the last frame */
  for (size_t i = 0; i < frame->data_size / 4; i++) {
    bool begins = p[2 * i] && !sound;
    sound = p[2 * i] != 0;
    if (begins) return mtl_media_time(mtl_rate_of(48000, 1), frame->media_index + i);
  }
  return 0;
}

static void take(int stream, const struct mtl_frame* frame) {
  static uint64_t event[STREAMS];
  uint64_t time = find_event(stream, frame);

  if (!time) return;
  event[stream] = time;
  for (int i = 0; i < STREAMS; i++)
    if (event[i] + MTL_MS(500) < time) return; /* that one has not come yet */
  printf("second %" PRIu64 ": sound %+" PRId64 " us, text %+" PRId64
         " us from the flash\n",
         event[VIDEO] / MTL_NS_PER_S % 60, (int64_t)(event[AUDIO] - event[VIDEO]) / 1000,
         (int64_t)(event[ANC] - event[VIDEO]) / 1000);
}

static int receive(int wake_fd) {
  while (1) {
    struct pollfd fd = {wake_fd, POLLIN, 0};
    eventfd_t news;
    if (poll(&fd, 1, -1) < 0) continue; /* a signal */
    eventfd_read(wake_fd, &news);       /* first this, then all frames */

    for (int i = 0; i < STREAMS; i++) {
      struct mtl_frame* frame;
      int ret;
      while ((ret = mtl_frame_acquire(rx[i], &frame, 0)) == 0) {
        take(i, frame);
        mtl_frame_release(frame);
      }
      if (ret == -ECANCELED) return 0; /* Ctrl-C */
      if (ret != -ETIMEDOUT) return ret;
    }
  }
  return 0;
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
      mtl_session_config_of(MTL_SESSION_RX, MTL_SESSION_ANC),
  };
  config[VIDEO].leg[0].ip = "239.168.85.40";
  config[VIDEO].video.width = 640;
  config[VIDEO].video.height = 360;
  config[VIDEO].video.fps = mtl_rate_of(25, 1);
  config[AUDIO].leg[0].ip = "239.168.85.41";
  config[AUDIO].audio.fmt = MTL_AUDIO_PCM16;
  config[AUDIO].audio.channels = 2;
  config[ANC].leg[0].ip = "239.168.85.42";
  config[ANC].anc.fps = config[VIDEO].video.fps; /* for media_index */

  mtl_handle mt;
  int ret = mtl_open(argc > 1 ? argv[1] : "kernel:lo", &mt);
  for (int i = 0; i < STREAMS && ret == 0; i++) {
    config[i].wake_fd = wake_fd; /* one for all */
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
