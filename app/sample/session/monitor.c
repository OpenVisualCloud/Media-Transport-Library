/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 */

/* Watch the video of TxVideoSessionSample: once a second the numbers, and what they mean.
 *
 *   MonitorSessionSample [ports]
 */

#include <inttypes.h>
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

static void report(void) {
  static struct mtl_session_status now; /* all 0 at the start */
  struct mtl_session_status last = now;
  int problems = mtl_session_check(rx, &now, sizeof(now));

  if (problems < 0) return;
  printf("%s\n", now.text); /* the first problem, or the rate */
  for (int cause = 1; cause < MTL_CAUSE_SLOTS; cause++) {
    uint64_t frames = now.frames_by_cause[cause] - last.frames_by_cause[cause];
    if (frames)
      printf("  %" PRIu64 " frames: %s\n", frames, mtl_cause_text((enum mtl_cause)cause));
  }
  if (now.pkts_lost > last.pkts_lost)
    printf("  %" PRIu64 " packets are lost\n", now.pkts_lost - last.pkts_lost);
}

int main(int argc, char** argv) {
  mtl_handle mt;
  if (mtl_open(argc > 1 ? argv[1] : "kernel:lo", &mt) < 0) return fail("open");

  struct mtl_session_config config =
      mtl_session_config_of(MTL_SESSION_RX, MTL_SESSION_VIDEO);
  config.leg[0].ip = "239.168.85.20";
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

  uint64_t next = mtl_ptp_read_time(mt) + MTL_NS_PER_S;
  int ret = 0;
  while (ret == 0 || ret == -ETIMEDOUT) {
    struct mtl_frame* frame;
    ret = mtl_frame_acquire(rx, &frame, MTL_MS(100));
    mtl_frame_release(frame); /* NULL is no error */
    if (mtl_ptp_read_time(mt) < next) continue;
    report();
    next += MTL_NS_PER_S;
  }
  if (ret != -ECANCELED) fail("acquire");

  mtl_session_free(rx);
  mtl_close(mt);
  return ret != -ECANCELED;
}
