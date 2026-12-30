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

static volatile sig_atomic_t stopped;

static void on_signal(int signal) {
  (void)signal;
  stopped = 1;
}

static int fail(const char* what) {
  fprintf(stderr, "%s: %s\n", what, mtl_last_error());
  return 1;
}

/* The numbers only grow: what counts is the difference to the last look. */
static const char* judge(const struct mtl_session_status* now,
                         const struct mtl_session_status* last) {
  if (now->leg[0].pkts == last->leg[0].pkts)
    return "nothing arrives: look at the sender, the address and the payload type";
  if (now->frames_lost[MTL_CAUSE_NO_BUFFER] > last->frames_lost[MTL_CAUSE_NO_BUFFER])
    return "this program holds the frames too long";
  if (now->frames_ok == last->frames_ok)
    return "no picture is complete: compare size and format, or many packets are lost";
  /* with MTL_SESSION_FLAG_INCOMPLETE they are in frames_damaged */
  if (now->frames_lost[MTL_CAUSE_PACKET_LOSS] + now->frames_damaged >
      last->frames_lost[MTL_CAUSE_PACKET_LOSS] + last->frames_damaged)
    return "packets are lost on the way";
  return "good";
}

static void report(mtl_session_handle rx, struct mtl_session_status* last) {
  struct mtl_session_status now;

  if (mtl_session_get_status(rx, &now, sizeof(now)) < 0) return;
  printf("ok %" PRIu64 ", no buffer %" PRIu64 ", packet loss %" PRIu64
         ", packets missing %" PRIu64 ": %s\n",
         now.frames_ok, now.frames_lost[MTL_CAUSE_NO_BUFFER],
         now.frames_lost[MTL_CAUSE_PACKET_LOSS], now.pkts_unrecovered, judge(&now, last));
  *last = now;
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
      .name = "monitor",
      .leg[0] = {.ip = "239.168.85.20", .udp_port = 20000},
      .video = {.width = 1920, .height = 1080, .fps = ST_FPS_P50},
  };
  mtl_session_handle rx;
  if (mtl_session_create(mt, &config, &rx) < 0) {
    fail("create");
    mtl_close(mt);
    return 1;
  }

  struct mtl_session_status last = {0};
  uint64_t next = mtl_ptp_read_time(mt) + ST_NS_PER_S;
  while (!stopped) {
    struct mtl_frame* frame;
    int ret = mtl_frame_acquire(rx, &frame, MTL_MS(100));
    if (ret == 0) mtl_frame_release(frame);
    if (ret < 0 && ret != -ETIMEDOUT) {
      fail("acquire");
      break;
    }
    if (mtl_ptp_read_time(mt) < next) continue;
    report(rx, &last);
    next += ST_NS_PER_S;
  }

  mtl_session_free(rx, 0);
  mtl_close(mt);
  return 0;
}
