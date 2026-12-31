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

static mtl_session_handle rx;

static void on_signal(int signal) {
  (void)signal;
  mtl_session_stop(rx);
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
  mtl_handle mt;
  if (mtl_open(argc > 1 ? argv[1] : "kernel:lo", &mt) < 0) return fail("open");

  struct mtl_session_config config =
      mtl_session_config_of(MTL_SESSION_RX, MTL_SESSION_VIDEO);
  config.leg[0].ip = "239.168.85.20";
  config.flags = MTL_SESSION_FLAG_TIMING_PARSER;
  config.video.width = 1920;
  config.video.height = 1080;
  config.video.fps = mtl_rate_of(50, 1);
  if (mtl_session_create(mt, &config, &rx) < 0) {
    fail("create");
    mtl_close(mt);
    return 1;
  }

  (void)signal(SIGINT, on_signal);
  (void)signal(SIGTERM, on_signal);

  struct verdict v = {0, 0, 0};
  struct mtl_frame* frame;
  int ret;
  while ((ret = mtl_frame_acquire(rx, &frame, MTL_FOREVER)) == 0) {
    look_at(frame, &v);
    mtl_frame_release(frame);
  }
  if (ret != -ECANCELED) fail("acquire"); /* that is Ctrl-C */

  mtl_session_free(rx);
  mtl_close(mt);
  return ret != -ECANCELED;
}
