/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 */

/* Receive the video of TxVideoSessionSample, and print once a second what came.
 *
 *   RxVideoSessionSample [ports]
 *
 * With two ports it receives the same packets on both (ST 2022-7), and uses the first
 * one of each pair that comes. Ctrl-C ends it.
 */

#include <inttypes.h>
#include <mtl/experimental/mtl_session.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>

static volatile sig_atomic_t stopped;

static void on_signal(int signal) {
  (void)signal;
  stopped = 1;
}

static int fail(const char* what) {
  fprintf(stderr, "%s: %s\n", what, mtl_last_error());
  return 1;
}

static void print_legs(mtl_session_handle rx) {
  struct mtl_session_status status;
  if (mtl_session_get_status(rx, &status, sizeof(status)) < 0) return;
  for (uint32_t i = 0; i < status.num_leg; i++)
    printf("leg %u: %" PRIu64 " packets, %" PRIu64 " missing\n", i, status.leg[i].pkts,
           status.leg[i].pkts_missing);
}

int main(int argc, char** argv) {
  const char* ports = argc > 1 ? argv[1] : "kernel:lo";
  (void)signal(SIGINT, on_signal);
  (void)signal(SIGTERM, on_signal);

  mtl_handle mt;
  if (mtl_open(ports, &mt) < 0) return fail("open");

  struct mtl_session_config config = {
      .size = sizeof(config),
      .dir = MTL_SESSION_RX,
      .media = MTL_SESSION_VIDEO,
      .name = "rx_sample",
      .leg[0] = {.ip = "239.168.85.20", .udp_port = 20000},
      .video = {.width = 1920,
                .height = 1080,
                .fps = ST_FPS_P50,
                .frame_fmt = ST_FRAME_FMT_YUV422PLANAR10LE,
                .wire_fmt = ST20_FMT_YUV_422_10BIT},
  };
  config.flags = MTL_SESSION_FLAG_INCOMPLETE; /* to count the damaged pictures too */
  if (strchr(ports, ','))
    config.leg[1] = (struct mtl_session_leg){.ip = "239.168.86.20", .udp_port = 20000};

  mtl_session_handle rx;
  if (mtl_session_create(mt, &config, &rx) < 0) {
    fail("create");
    mtl_close(mt);
    return 1;
  }

  int ret = 0;
  uint32_t complete = 0, damaged = 0;
  while (!stopped) {
    struct mtl_frame* frame;
    ret = mtl_frame_acquire(rx, &frame, MTL_MS(1000));
    if (ret == -ETIMEDOUT) {
      printf("no frame for a second\n");
      continue;
    }
    if (ret < 0) {
      fail("acquire");
      break;
    }
    if (frame->cause) {
      damaged++;
    } else if (complete++ % 50 == 0) {
      const uint16_t* brightness = frame->addr[0];
      printf("%u complete, %u damaged, brightness %u\n", complete, damaged,
             brightness[0]);
    }
    mtl_frame_release(frame);
  }

  printf("%u complete, %u damaged\n", complete, damaged);
  print_legs(rx);
  mtl_session_free(rx, 0);
  mtl_close(mt);
  return ret == -EIO;
}
