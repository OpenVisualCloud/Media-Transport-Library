/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 */

/* Send and receive compressed video of a codec that your program has. In place of the
 * codec, encode() and decode() here write and check a few bytes: the frames have
 * different sizes, as those of a real codec.
 *
 *   CompressedSessionSample [ports]
 */

#include <mtl/experimental/mtl_session.h>
#include <stdio.h>
#include <string.h>

#define FRAMES 100
#define MOST_BYTES 200000 /* of one compressed frame */

static size_t encode(void* to, size_t most, uint32_t n) {
  size_t size = most / 2 + n * 997;
  memset(to, (int)n, size);
  return size;
}

static bool decode(const uint8_t* from, size_t size, uint32_t* n) {
  *n = from[0];
  return size == MOST_BYTES / 2 + *n * 997 && from[size - 1] == *n;
}

static int send_one(mtl_session_handle tx, uint32_t n) {
  struct mtl_frame* frame;
  int ret = mtl_frame_acquire(tx, &frame, MTL_MS(1000));
  if (ret < 0) return ret;
  frame->data_size = encode(frame->addr[0], frame->buffer_size, n);
  ret = mtl_frame_submit(tx, frame, 0);
  mtl_frame_release(frame);
  return ret;
}

static int receive_all(mtl_session_handle rx, uint64_t timeout_ns, uint32_t* good) {
  struct mtl_frame* frame;
  int ret;
  while ((ret = mtl_frame_acquire(rx, &frame, timeout_ns)) == 0) {
    uint32_t n;
    if (decode(frame->addr[0], frame->data_size, &n))
      (*good)++;
    else
      printf("a wrong frame of %zu bytes\n", frame->data_size);
    mtl_frame_release(frame);
  }
  return ret == -ETIMEDOUT ? 0 : ret;
}

int main(int argc, char** argv) {
  struct mtl_session_config config = {
      .size = sizeof(config),
      .dir = MTL_SESSION_RX,
      .media = MTL_SESSION_COMPRESSED,
      .name = "compressed",
      .leg[0] = {.ip = "239.168.85.50", .udp_port = 20000},
      .video = {.width = 1920, .height = 1080, .fps = ST_FPS_P25},
      .codec = {.codec = ST22_CODEC_JPEGXS, .codestream_size = MOST_BYTES},
  };
  config.video.frame_fmt = ST_FRAME_FMT_JPEGXS_CODESTREAM; /* compressed in memory too */

  mtl_handle mt;
  mtl_session_handle rx = NULL, tx = NULL;
  int ret = mtl_open(argc > 1 ? argv[1] : "kernel:lo", &mt);
  if (ret == 0) ret = mtl_session_create(mt, &config, &rx);
  config.dir = MTL_SESSION_TX;
  if (ret == 0) ret = mtl_session_create(mt, &config, &tx);

  uint32_t good = 0;
  for (uint32_t n = 0; n < FRAMES && ret == 0; n++) {
    ret = send_one(tx, n);
    if (ret == 0) ret = receive_all(rx, 0, &good);
  }
  if (ret == 0) ret = receive_all(rx, MTL_MS(500), &good);
  if (ret < 0) fprintf(stderr, "%s\n", mtl_last_error());
  printf("%u of %d frames came back\n", good, FRAMES);

  if (tx) mtl_session_free(tx, MTL_MS(1000));
  if (rx) mtl_session_free(rx, 0);
  if (mt) mtl_close(mt);
  return good != FRAMES;
}
