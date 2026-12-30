/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 */

/* A live source with video, audio and ANC in step. At each full second the picture is
 * white, a sound begins, and the ANC data says "flash". LiveRxSessionSample checks that
 * the three belong to the same moment.
 *
 *   LiveTxSessionSample [ports]
 */

#include <arpa/inet.h>
#include <mtl/experimental/mtl_session.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

#define FPS ST_FPS_P25
#define RATE 48000
#define SAMPLES 480 /* of each channel in one audio frame: 10 ms */
/* A picture is ready one frame time after it began. The second one is for the work. */
#define DELAY MTL_MS(2 * 40)

enum { VIDEO, AUDIO, ANC, STREAMS };

static const struct mtl_session_config configs[STREAMS] = {
    [VIDEO] = {.size = sizeof(struct mtl_session_config),
               .name = "video",
               .dir = MTL_SESSION_TX,
               .media = MTL_SESSION_VIDEO,
               .leg[0] = {.ip = "239.168.85.40", .udp_port = 20000},
               .video = {.width = 640, .height = 360, .fps = FPS},
               .delay_ns = DELAY},
    [AUDIO] = {.size = sizeof(struct mtl_session_config),
               .name = "audio",
               .dir = MTL_SESSION_TX,
               .media = MTL_SESSION_AUDIO,
               .leg[0] = {.ip = "239.168.85.41", .udp_port = 20000},
               .audio = {.fmt = ST30_FMT_PCM16, .channels = 2, .frame_samples = SAMPLES},
               .frame_count = 16, /* 160 ms, as long as 4 pictures */
               .delay_ns = DELAY},
    [ANC] = {.size = sizeof(struct mtl_session_config),
             .name = "anc",
             .dir = MTL_SESSION_TX,
             .media = MTL_SESSION_ANC,
             .leg[0] = {.ip = "239.168.85.42", .udp_port = 20000},
             .anc = {.fps = FPS},
             .delay_ns = DELAY},
};

static volatile sig_atomic_t stopped;

static void on_signal(int signal) {
  (void)signal;
  stopped = 1;
}

/* index: the number of the picture, for audio that of the first sample */
static void fill(int stream, struct mtl_frame* frame, uint64_t index) {
  if (stream == VIDEO) {
    uint16_t* p = frame->addr[0];
    size_t values = frame->data_size / 2;
    for (size_t i = 0; i < values; i++) /* the first half is brightness */
      p[i] = i >= values / 2 ? 512 : index % 25 ? 64 : 940;
  } else if (stream == AUDIO) {
    int16_t* p = frame->addr[0]; /* big-endian: high byte first */
    for (int i = 0; i < SAMPLES; i++, p += 2) {
      uint64_t sample = index + i;
      p[0] = p[1] = htons(sample % RATE < 4800 ? (sample % 48 < 24 ? 8000 : -8000) : 0);
    }
  } else {
    const char* text = index % 25 ? "dark" : "flash";
    frame->data_size = strlen(text);
    memcpy(frame->addr[0], text, frame->data_size);
    frame->anc_meta[0] = (struct st40_meta){
        .line_number = 9, .did = 0x52, .sdid = 0x01, .udw_size = frame->data_size};
    frame->anc_meta_num = 1;
  }
}

static int send_frame(mtl_session_handle tx, int stream, uint64_t index, uint64_t time) {
  struct mtl_frame* frame;
  int ret = mtl_frame_acquire(tx, &frame, 0);
  if (ret == -ETIMEDOUT) return 0; /* behind: leave this one out */
  if (ret < 0) return ret;
  if (frame->cause) printf("stream %d: cause %d\n", stream, frame->cause);
  fill(stream, frame, index);
  ret = mtl_frame_submit(tx, frame, time);
  mtl_frame_release(frame);
  return ret;
}

static int run(mtl_handle mt, const mtl_session_handle* tx) {
  /* a moment at which a picture and a sample begin together */
  uint64_t start = st_common_start(FPS, mtl_ptp_read_time(mt));
  uint64_t picture = st_frame_index_at(FPS, start);
  uint64_t sample = st_sample_index_at(RATE, start);
  int ret = 0;

  for (; !stopped && ret == 0; picture++) {
    /* a camera has the picture when the next one begins */
    uint64_t ready = st_frame_media_time(FPS, picture + 1);
    uint64_t now = mtl_ptp_read_time(mt);
    if (ready > now) nanosleep(&(struct timespec){.tv_nsec = ready - now}, NULL);

    uint64_t time = st_frame_media_time(FPS, picture);
    ret = send_frame(tx[VIDEO], VIDEO, picture, time);
    if (ret == 0) ret = send_frame(tx[ANC], ANC, picture, time);
    /* and the sound up to now */
    for (; ret == 0 && st_sample_media_time(RATE, sample) < ready; sample += SAMPLES)
      ret = send_frame(tx[AUDIO], AUDIO, sample, st_sample_media_time(RATE, sample));
  }
  return ret;
}

int main(int argc, char** argv) {
  (void)signal(SIGINT, on_signal);
  (void)signal(SIGTERM, on_signal);

  mtl_handle mt;
  mtl_session_handle tx[STREAMS] = {NULL};
  int ret = mtl_open(argc > 1 ? argv[1] : "kernel:lo", &mt);
  for (int i = 0; i < STREAMS && ret == 0; i++)
    ret = mtl_session_create(mt, &configs[i], &tx[i]);
  if (ret == 0) ret = run(mt, tx);
  if (ret < 0) fprintf(stderr, "%s\n", mtl_last_error());

  for (int i = 0; i < STREAMS; i++)
    if (tx[i]) mtl_session_free(tx[i], MTL_MS(1000));
  if (mt) mtl_close(mt);
  return ret < 0;
}
