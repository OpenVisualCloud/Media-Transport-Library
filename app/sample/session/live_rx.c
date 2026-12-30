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

static volatile sig_atomic_t stopped;

static void on_signal(int signal) {
  (void)signal;
  stopped = 1;
}

/* The media time of the flash, the first sound or the text. 0: it is not in the frame. */
static uint64_t find_event(int stream, const struct mtl_frame* frame) {
  if (stream == VIDEO)
    return *(const uint16_t*)frame->addr[0] > 500 ? frame->media_time : 0;
  if (stream == ANC)
    return frame->data_size >= 5 && !memcmp(frame->addr[0], "flash", 5)
               ? frame->media_time
               : 0;
  const int16_t* p = frame->addr[0];
  static bool sound; /* it goes on from the last frame */
  for (size_t i = 0; i < frame->data_size / 4; i++) {
    bool begins = p[2 * i] && !sound;
    sound = p[2 * i] != 0;
    if (begins) return st_sample_media_time(48000, frame->media_index + i);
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
         event[VIDEO] / ST_NS_PER_S % 60, (int64_t)(event[AUDIO] - event[VIDEO]) / 1000,
         (int64_t)(event[ANC] - event[VIDEO]) / 1000);
}

static int receive(const mtl_session_handle* rx, int wake_fd) {
  while (!stopped) {
    struct pollfd fd = {.fd = wake_fd, .events = POLLIN};
    eventfd_t news;
    if (poll(&fd, 1, 1000) <= 0) continue; /* nothing for a second, or a signal */
    eventfd_read(wake_fd, &news);          /* first this, then all frames */

    for (int i = 0; i < STREAMS; i++) {
      struct mtl_frame* frame;
      int ret;
      while ((ret = mtl_frame_acquire(rx[i], &frame, 0)) == 0) {
        take(i, frame);
        mtl_frame_release(frame);
      }
      if (ret != -ETIMEDOUT) return ret;
    }
  }
  return 0;
}

int main(int argc, char** argv) {
  (void)signal(SIGINT, on_signal);
  (void)signal(SIGTERM, on_signal);
  int wake_fd = eventfd(0, EFD_NONBLOCK);
  if (wake_fd < 0) {
    perror("eventfd");
    return 1;
  }

  struct mtl_session_config configs[STREAMS] = {
      [VIDEO] = {.name = "video",
                 .media = MTL_SESSION_VIDEO,
                 .leg[0] = {.ip = "239.168.85.40", .udp_port = 20000},
                 .video = {.width = 640, .height = 360, .fps = ST_FPS_P25}},
      [AUDIO] = {.name = "audio",
                 .media = MTL_SESSION_AUDIO,
                 .leg[0] = {.ip = "239.168.85.41", .udp_port = 20000},
                 .audio = {.fmt = ST30_FMT_PCM16, .channels = 2}},
      [ANC] = {.name = "anc",
               .media = MTL_SESSION_ANC,
               .leg[0] = {.ip = "239.168.85.42", .udp_port = 20000}},
  };
  mtl_handle mt;
  mtl_session_handle rx[STREAMS] = {NULL};
  int ret = mtl_open(argc > 1 ? argv[1] : "kernel:lo", &mt);
  for (int i = 0; i < STREAMS && ret == 0; i++) {
    configs[i].size = sizeof(configs[i]);
    configs[i].dir = MTL_SESSION_RX;
    configs[i].wake_fd = wake_fd; /* one for all */
    ret = mtl_session_create(mt, &configs[i], &rx[i]);
  }
  if (ret == 0) ret = receive(rx, wake_fd);
  if (ret < 0) fprintf(stderr, "%s\n", mtl_last_error());

  for (int i = 0; i < STREAMS; i++)
    if (rx[i]) mtl_session_free(rx[i], 0);
  if (mt) mtl_close(mt);
  close(wake_fd);
  return ret < 0;
}
