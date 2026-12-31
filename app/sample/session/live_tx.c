/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 */

/* A live source of video, audio and ANC in step, until Ctrl-C: at each full second the
 * picture is white, a sound begins, and the ANC data says "flash".
 *
 *   LiveTxSessionSample [ports]
 */

#include <arpa/inet.h>
#include <inttypes.h>
#include <mtl/experimental/mtl_session.h>
#include <signal.h>
#include <stdio.h>
#include <time.h>

enum { VIDEO, ANC, AUDIO, STREAMS };

struct stream {
  mtl_session_handle tx;
  struct mtl_session_info info;
  uint64_t index; /* of its next frame */
};

static struct stream streams[STREAMS];

static void on_signal(int signal) {
  (void)signal;
  for (int i = 0; i < STREAMS; i++) mtl_session_stop(streams[i].tx);
}

static void fill(int stream, struct mtl_frame* frame, uint64_t index) {
  if (stream == VIDEO) {
    uint16_t* p = (uint16_t*)frame->addr[0];
    size_t values = frame->data_size / 2;
    for (size_t i = 0; i < values; i++) /* the first half is brightness */
      p[i] = i >= values / 2 ? 512 : index % 25 ? 64 : 940;
  } else if (stream == AUDIO) {
    uint16_t* p = (uint16_t*)frame->addr[0]; /* two channels, high byte first */
    for (size_t i = 0; i < frame->data_size / 4; i++, index++, p += 2) {
      int16_t value = index % 48 < 24 ? 8000 : -8000; /* 1 kHz for 0.1 s */
      p[0] = p[1] = htons(index % 48000 < 4800 ? (uint16_t)value : 0);
    }
  } else {
    const char* text = index % 25 ? "dark" : "flash";
    struct st40_meta* packet = &frame->anc_meta[0];
    frame->data_size = strlen(text);
    memcpy(frame->addr[0], text, frame->data_size);
    memset(packet, 0, sizeof(*packet));
    packet->line_number = 9;
    packet->did = 0x52;
    packet->sdid = 0x01;
    packet->udw_size = (uint16_t)frame->data_size;
    frame->anc_meta_num = 1;
  }
}

/* The next frame of a stream, with the media time that belongs to its number. */
static int send_frame(int stream) {
  struct stream* s = &streams[stream];
  uint64_t index = s->index;
  struct mtl_frame* frame;

  s->index += s->info.index_step;
  int ret = mtl_frame_acquire(s->tx, &frame, 0);
  if (ret == -ETIMEDOUT) return 0; /* we are behind: leave this one out */
  if (ret < 0) return ret;
  if (frame->cause) printf("stream %d: %s\n", stream, mtl_cause_text(frame->cause));
  fill(stream, frame, index);
  ret = mtl_frame_submit(s->tx, frame, mtl_media_time(s->info.rate, index));
  mtl_frame_release(frame);
  return ret;
}

static void sleep_until(mtl_handle mt, uint64_t time) {
  uint64_t now = mtl_ptp_read_time(mt);
  struct timespec ts = {0, 0};
  if (time <= now) return;
  ts.tv_sec = (time_t)((time - now) / MTL_NS_PER_S);
  ts.tv_nsec = (long)((time - now) % MTL_NS_PER_S);
  nanosleep(&ts, NULL);
}

static int send_live(mtl_handle mt) {
  /* a moment at which a picture and a sample begin together */
  uint64_t start = mtl_common_start(streams[VIDEO].info.rate, mtl_ptp_read_time(mt));
  int ret = 0;

  for (int i = 0; i < STREAMS; i++)
    streams[i].index = mtl_index_at(streams[i].info.rate, start);
  while (ret == 0) {
    /* a camera has the picture when the next one begins */
    uint64_t ready = mtl_media_time(streams[VIDEO].info.rate, streams[VIDEO].index + 1);
    sleep_until(mt, ready);
    ret = send_frame(VIDEO);
    if (ret == 0) ret = send_frame(ANC);
    /* and the sound up to now */
    while (ret == 0 &&
           mtl_media_time(streams[AUDIO].info.rate, streams[AUDIO].index) < ready)
      ret = send_frame(AUDIO);
  }
  if (ret != -ECANCELED) return ret;
  ret = 0; /* Ctrl-C: the last frames too */
  for (int i = 0; i < STREAMS && ret == 0; i++)
    ret = mtl_session_drain(streams[i].tx, MTL_MS(1500));
  return ret;
}

static void report(int stream) {
  struct mtl_session_status status;
  memset(&status, 0, sizeof(status));
  if (mtl_session_check(streams[stream].tx, &status, sizeof(status)) >= 0)
    printf("stream %d: %" PRIu64 " frames sent\n", stream, status.frames_ok);
}

int main(int argc, char** argv) {
  struct mtl_session_config config[STREAMS] = {
      mtl_session_config_of(MTL_SESSION_TX, MTL_SESSION_VIDEO),
      mtl_session_config_of(MTL_SESSION_TX, MTL_SESSION_ANC),
      mtl_session_config_of(MTL_SESSION_TX, MTL_SESSION_AUDIO),
  };
  config[VIDEO].leg[0].ip = "239.168.85.40";
  config[VIDEO].video.width = 640;
  config[VIDEO].video.height = 360;
  config[VIDEO].video.fps = mtl_rate_of(25, 1);
  config[ANC].leg[0].ip = "239.168.85.42";
  config[ANC].anc.fps = config[VIDEO].video.fps;
  config[AUDIO].leg[0].ip = "239.168.85.41";
  config[AUDIO].audio.fmt = MTL_AUDIO_PCM16;
  config[AUDIO].audio.channels = 2;
  config[AUDIO].frame_count = 16; /* 160 ms, as long as 4 pictures */

  mtl_handle mt;
  int ret = mtl_open(argc > 1 ? argv[1] : "kernel:lo", &mt);
  for (int i = 0; i < STREAMS && ret == 0; i++) {
    struct stream* s = &streams[i];
    /* a picture is ready one frame time after it began, the second one is for the work */
    config[i].delay_ns = MTL_MS(80);
    ret = mtl_session_create(mt, &config[i], &s->tx);
    if (ret == 0) ret = mtl_session_get_info(s->tx, &s->info, sizeof(s->info));
  }
  if (ret == 0) {
    (void)signal(SIGINT, on_signal);
    (void)signal(SIGTERM, on_signal);
    for (int i = 0; i < STREAMS; i++)
      printf("stream %d: to %s, until Ctrl-C\n", i, config[i].leg[0].ip);
    ret = send_live(mt);
    for (int i = 0; i < STREAMS; i++) report(i);
  }
  if (ret < 0) fprintf(stderr, "%s\n", mtl_last_error());
  for (int i = 0; i < STREAMS; i++) mtl_session_free(streams[i].tx);
  mtl_close(mt);
  return ret < 0;
}
