/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 */

/* Measure the packet timing of TxVideoSessionSample against ST 2110-21, and print once a
 * second how many frames were narrow, wide or neither.
 *
 *   TimingSessionSample [ports]
 *
 * A good answer needs a network card that puts a time on each packet.
 */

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

struct verdict {
  uint32_t narrow, wide, failed;
};

static void look_at(const struct mtl_frame* frame, struct verdict* v) {
  const struct st20_rx_tp_meta* t = frame->timing[0]; /* of leg 0 */
  if (!t) return;
  if (t->compliant == ST_RX_TP_COMPLIANT_NARROW)
    v->narrow++;
  else if (t->compliant == ST_RX_TP_COMPLIANT_WIDE)
    v->wide++;
  else
    v->failed++;

  if ((v->narrow + v->wide + v->failed) % 50) return;
  printf("narrow %u, wide %u, failed %u", v->narrow, v->wide, v->failed);
  if (t->compliant == ST_RX_TP_COMPLIANT_FAILED) printf(": %s", t->failed_cause);
  printf(". The last frame: first packet after %d us, most packets in a burst %d\n",
         t->fpt / 1000, t->cinst_max);
}

int main(int argc, char** argv) {
  (void)signal(SIGINT, on_signal);
  (void)signal(SIGTERM, on_signal);

  mtl_handle mt;
  if (mtl_open(argc > 1 ? argv[1] : "kernel:lo", &mt) < 0) return fail("open");

  struct mtl_session_config config = {
      .size = sizeof(config),
      .dir = MTL_SESSION_RX,
      .media = MTL_SESSION_VIDEO,
      .name = "timing",
      .flags = MTL_SESSION_FLAG_TIMING_PARSER,
      .leg[0] = {.ip = "239.168.85.20", .udp_port = 20000},
      .video = {.width = 1920, .height = 1080, .fps = ST_FPS_P50},
  };
  mtl_session_handle rx;
  if (mtl_session_create(mt, &config, &rx) < 0) {
    fail("create");
    mtl_close(mt);
    return 1;
  }

  struct verdict v = {0};
  while (!stopped) {
    struct mtl_frame* frame;
    int ret = mtl_frame_acquire(rx, &frame, MTL_MS(100));
    if (ret == -ETIMEDOUT) continue;
    if (ret < 0) {
      fail("acquire");
      break;
    }
    look_at(frame, &v);
    mtl_frame_release(frame);
  }

  mtl_session_free(rx, 0);
  mtl_close(mt);
  return 0;
}
