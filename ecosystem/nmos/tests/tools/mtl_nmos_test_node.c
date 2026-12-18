/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 *
 * mtl_nmos_test_node: the node the end to end tests drive, on the mtl_nmos C API only.
 *
 *   mtl_nmos_test_node --port kernel:eth0 [--rport kernel:eth1] --lcores 9,10 \
 *     --label node-a --seed node-a.lab --host 198.18.10.11 \
 *     --registry http://198.18.10.2:8010 \
 *     --tx tx1,239.10.0.1[,20000[,239.20.0.1]] --rx rx1,239.10.0.1[,20000] ...
 *
 * Senders send a moving pattern all the time, whatever the NMOS state; receivers count
 * frames, record which sender they come from (a tag in the frame) and count the frames
 * missing in its numbering, delivered twice or behind. Audio has the tag in each packet
 * and counts packets. Stats are written as JSON (--stats), plus a copy of
 * /proc/net/igmp and /proc/net/mcfilter (--igmp). The node exits with 1 when a
 * session fails to create or mtl_nmos_node_free fails.
 */
#include <arpa/inet.h>
#include <errno.h>
#include <inttypes.h>
#include <mtl_nmos.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define MAX_SESSIONS 128
#define TAG_OFF 8
#define TAG_LEN 16
#define TX_PT 96
#define TX30_PT 97
/* the main loop wakes this often to see a signal, and writes the stats once a second */
#define MAIN_LOOP_US (100 * 1000)
/* with --cmd, it wakes this often to run the commands of the tests */
#define CMD_LOOP_US (10 * 1000)
/* a --user-ts sender checks the PTP time this often for the due time of its frame */
#define USER_TS_POLL_US 1000

enum kind { K_TX20, K_RX20, K_TX30, K_RX30 };
static const char* kind_str[] = {"st20p_tx", "st20p_rx", "st30p_tx", "st30p_rx"};

struct session {
  int idx;
  enum kind k;
  char name[32];
  char ip[2][32];
  uint16_t port;
  /* MTL */
  void* handle;
  struct st20p_tx_ops tx20;
  struct st20p_rx_ops rx20;
  struct st30p_tx_ops tx30;
  struct st30p_rx_ops rx30;
  /* NMOS binding */
  mtl_nmos_res_handle res;
  /* app */
  pthread_t thread;
  bool thread_started;
  atomic_uint_fast64_t frames;
  /* rx: frames missing in the sender's numbering, frame number of the last */
  atomic_uint_fast64_t lost;
  /* rx: frames of the sender delivered again (same number) or behind the one before */
  atomic_uint_fast64_t dup, back;
  atomic_uint_fast64_t last_n;
  char last_tag[TAG_LEN + 1];
  pthread_mutex_t tag_lock;
  /* tx video: RTP timestamps of the app (--user-ts), this much behind (cmd "shift") */
  bool user_ts;
  atomic_int_fast64_t ts_shift_ns;
};

static struct {
  char port[2][MTL_PORT_MAX_LEN];
  uint8_t rgateway[MTL_IP_ADDR_LEN]; /* the gateway of the --rport port */
  const char* lcores;
  int main_lcore;
  const char* label;
  const char* seed;
  const char* host;
  const char* registry;
  const char* nmos_cpus;
  uint16_t http_port;
  int log_level;
  uint32_t width, height;
  enum st_fps fps;
  uint8_t rx_pt, rx30_pt;
  const char* stats;
  const char* igmp;
  const char* ready;
  const char* cmd; /* command file polled by the main loop (tests) */
  int arp_timeout; /* s, default 1 */
  int txq, rxq;    /* queues per port, -1: one per session and one more */
  bool phc2sys;    /* MTL_FLAG_PTP_ENABLE and MTL_FLAG_PHC2SYS_ENABLE */
  struct session s[MAX_SESSIONS];
  int n;
  mtl_handle mt;
  struct mtl_init_params param;
  mtl_nmos_node_handle node;
  volatile sig_atomic_t stop;
} g = {.main_lcore = -1,
       .width = 640,
       .height = 360,
       .fps = ST_FPS_P25,
       .rx_pt = 96,
       .rx30_pt = 97,
       .log_level = 2,
       .txq = -1,
       .rxq = -1};

static double now_s(void) {
  struct timespec ts;

  (void)clock_gettime(CLOCK_MONOTONIC, &ts);
  return (double)ts.tv_sec + (double)ts.tv_nsec / 1e9;
}

static double real_s(void) {
  struct timespec ts;

  (void)clock_gettime(CLOCK_REALTIME, &ts);
  return (double)ts.tv_sec + (double)ts.tv_nsec / 1e9;
}

static void app_log(void* priv, enum mtl_log_level level, const char* msg) {
  const char* n = level >= MTL_LOG_LEVEL_ERR       ? "ERR"
                  : level >= MTL_LOG_LEVEL_WARNING ? "WARN"
                  : level >= MTL_LOG_LEVEL_INFO    ? "INFO"
                                                   : "DEBUG";

  (void)priv;
  fprintf(stderr, "%.3f %.3f NMOS %s: %s\n", now_s(), real_s(), n, msg);
}

static void fill_tag(struct session* s, uint8_t* p, uint64_t n) {
  p[0] = 'M', p[1] = 'N';
  p[2] = (uint8_t)s->idx;
  p[3] = 0;
  p[4] = (uint8_t)(n >> 24), p[5] = (uint8_t)(n >> 16), p[6] = (uint8_t)(n >> 8);
  p[7] = (uint8_t)n;
  memset(p + TAG_OFF, 0, TAG_LEN);
  memcpy(p + TAG_OFF, s->name, strnlen(s->name, TAG_LEN - 1));
}

static void read_tag(struct session* s, const uint8_t* p, size_t len) {
  char t[TAG_LEN + 1] = "?";
  bool tagged = false;
  uint64_t n = 0;

  if (len >= TAG_OFF + TAG_LEN && p[0] == 'M' && p[1] == 'N') {
    memcpy(t, p + TAG_OFF, TAG_LEN);
    t[TAG_LEN] = 0;
    n = ((uint64_t)p[4] << 24) | ((uint64_t)p[5] << 16) | ((uint64_t)p[6] << 8) | p[7];
    tagged = true;
  }
  pthread_mutex_lock(&s->tag_lock);
  /* same sender as the frame before: a jump in its numbering lost frames, the same
   * number came twice, a lower one came late or the sender restarted */
  if (tagged && !strcmp(s->last_tag, t)) {
    if (n > s->last_n + 1)
      s->lost += n - s->last_n - 1;
    else if (n == s->last_n)
      s->dup++;
    else if (n < s->last_n)
      s->back++;
  }
  snprintf(s->last_tag, sizeof(s->last_tag), "%s", t);
  pthread_mutex_unlock(&s->tag_lock);
  s->last_n = n;
}

static void* tx20_thread(void* arg) {
  struct session* s = arg;
  st20p_tx_handle h = s->handle;
  uint64_t n = 0;
  struct st_frame* f;
  uint8_t* p;
  size_t line, band;
  uint32_t lines;
  /* --user-ts: frame n is due n frame times after an epoch of the PTP clock and has its
   * due time less the shift as timestamp, so a shift is a sender on a clock behind. The
   * thread puts each frame one frame time before it is due: MTL paces an unshifted
   * frame to its due time and sends a shifted one, late for it, at once. Either way
   * the stream keeps its frame rate and only its RTP timestamps move. */
  const uint64_t frame_ns = (uint64_t)(1e9 / st_frame_rate(g.fps));
  const uint64_t ts0 = (mtl_ptp_read_time(g.mt) / frame_ns + 2) * frame_ns;

  while (!g.stop) {
    while (s->user_ts && !g.stop &&
           mtl_ptp_read_time(g.mt) + frame_ns < ts0 + n * frame_ns)
      usleep(USER_TS_POLL_US);
    f = st20p_tx_get_frame(h);
    if (!f) continue;
    p = f->addr[0];
    line = f->linesize[0];
    lines = (uint32_t)(line ? f->data_size / line : 0);
    /* moving bar: a 40-byte column band that moves every frame */
    memset(p, 0x80, f->data_size);
    band = line ? (n * 40) % line : 0;
    for (uint32_t y = 0; y < lines; y++)
      memset(p + y * line + band, 0xf0, line - band < 40 ? line - band : 40);
    fill_tag(s, p, n);
    if (s->user_ts) {
      f->tfmt = ST10_TIMESTAMP_FMT_TAI;
      f->timestamp = ts0 + n * frame_ns - (uint64_t)s->ts_shift_ns;
    }
    st20p_tx_put_frame(h, f);
    n++;
    s->frames++;
  }
  return NULL;
}

static void* rx20_thread(void* arg) {
  struct session* s = arg;
  st20p_rx_handle h = s->handle;
  struct st_frame* f;

  while (!g.stop) {
    f = st20p_rx_get_frame(h);
    if (!f) continue;
    read_tag(s, f->addr[0], f->data_size);
    st20p_rx_put_frame(h, f);
    s->frames++;
  }
  return NULL;
}

/* the payload of one audio packet in the format that create_session() set: each one has
 * the tag of the senders and receivers of this node */
static size_t pkt30_size(enum st30_fmt fmt, enum st30_ptime ptime,
                         enum st30_sampling sampling, uint16_t channel) {
  const int n = st30_get_packet_size(fmt, ptime, sampling, channel);

  return n > 0 ? (size_t)n : 0;
}

static void* tx30_thread(void* arg) {
  struct session* s = arg;
  st30p_tx_handle h = s->handle;
  const size_t pkt =
      pkt30_size(s->tx30.fmt, s->tx30.ptime, s->tx30.sampling, s->tx30.channel);
  uint64_t n = 0, np = 0;
  struct st30_frame* f;

  while (!g.stop) {
    f = st30p_tx_get_frame(h);
    if (!f) continue;
    memset(f->addr, (int)(n & 0xff), f->data_size);
    /* a receiver frame need not start where a sender frame does: tag each packet */
    for (size_t off = 0; pkt >= TAG_OFF + TAG_LEN && off + pkt <= f->data_size;
         off += pkt)
      fill_tag(s, (uint8_t*)f->addr + off, np++);
    st30p_tx_put_frame(h, f);
    n++;
    s->frames++;
  }
  return NULL;
}

static void* rx30_thread(void* arg) {
  struct session* s = arg;
  st30p_rx_handle h = s->handle;
  const size_t pkt =
      pkt30_size(s->rx30.fmt, s->rx30.ptime, s->rx30.sampling, s->rx30.channel);
  struct st30_frame* f;

  while (!g.stop) {
    f = st30p_rx_get_frame(h);
    if (!f) continue;
    for (size_t off = 0; pkt && off + pkt <= f->data_size; off += pkt)
      read_tag(s, (uint8_t*)f->addr + off, pkt);
    st30p_rx_put_frame(h, f);
    s->frames++;
  }
  return NULL;
}

static int parse_ip(const char* s, uint8_t out[MTL_IP_ADDR_LEN]) {
  return inet_pton(AF_INET, s, out) == 1 ? 0 : -EINVAL;
}

static void fill_meta(struct session* s, struct mtl_nmos_res_meta* m) {
  memset(m, 0, sizeof(*m));
  m->name = s->name;
  if (s->k == K_TX30 || s->k == K_RX30) m->channel_order = "SMPTE2110.(ST)";
}

static int bind_session(struct session* s) {
  struct mtl_nmos_res_meta m;
  mtl_nmos_res_handle r = NULL;

  fill_meta(s, &m);
  switch (s->k) {
    case K_TX20:
      r = mtl_nmos_add_st20p_tx(g.node, s->handle, &s->tx20, &m);
      break;
    case K_RX20:
      r = mtl_nmos_add_st20p_rx(g.node, s->handle, &s->rx20, &m);
      break;
    case K_TX30:
      r = mtl_nmos_add_st30p_tx(g.node, s->handle, &s->tx30, &m);
      break;
    case K_RX30:
      r = mtl_nmos_add_st30p_rx(g.node, s->handle, &s->rx30, &m);
      break;
  }
  if (!r) return -EIO;
  s->res = r;
  return 0;
}

static void fill_ports(struct session* s) {
  const int legs = s->ip[1][0] ? 2 : 1;
  struct st_tx_port* tp;
  struct st_rx_port* rp;

  if (s->k == K_TX20 || s->k == K_TX30) {
    tp = s->k == K_TX20 ? &s->tx20.port : &s->tx30.port;
    tp->num_port = (uint8_t)legs;
    for (int i = 0; i < legs; i++) {
      snprintf(tp->port[i], MTL_PORT_MAX_LEN, "%s", g.port[i]);
      parse_ip(s->ip[i], tp->dip_addr[i]);
      tp->udp_port[i] = s->port;
      tp->udp_src_port[i] = s->port; /* non-zero: required by mtl_nmos */
    }
  } else {
    rp = s->k == K_RX20 ? &s->rx20.port : &s->rx30.port;
    rp->num_port = (uint8_t)legs;
    for (int i = 0; i < legs; i++) {
      snprintf(rp->port[i], MTL_PORT_MAX_LEN, "%s", g.port[i]);
      parse_ip(s->ip[i], rp->ip_addr[i]);
      rp->udp_port[i] = s->port;
    }
  }
}

static int start_session_thread(struct session* s) {
  void* (*fn)(void*) = s->k == K_TX20   ? tx20_thread
                       : s->k == K_RX20 ? rx20_thread
                       : s->k == K_TX30 ? tx30_thread
                                        : rx30_thread;
  const int ret = pthread_create(&s->thread, NULL, fn, s);

  if (ret) {
    fprintf(stderr, "APP %s: pthread_create failed %d\n", s->name, ret);
    return -ret;
  }
  s->thread_started = true;
  return 0;
}

static int create_session(struct session* s) {
  struct st20p_tx_ops* t20 = &s->tx20;
  struct st20p_rx_ops* r20 = &s->rx20;
  struct st30p_tx_ops* t30 = &s->tx30;
  struct st30p_rx_ops* r30 = &s->rx30;
  int ret;

  fill_ports(s);
  switch (s->k) {
    case K_TX20:
      t20->name = s->name;
      t20->priv = s;
      t20->port.payload_type = TX_PT;
      t20->width = g.width;
      t20->height = g.height;
      t20->fps = g.fps;
      t20->input_fmt =
          ST_FRAME_FMT_YUV422RFC4175PG2BE10; /* no conversion: tag on the wire */
      t20->transport_fmt = ST20_FMT_YUV_422_10BIT;
      t20->transport_packing = ST20_PACKING_BPM;
      t20->device = ST_PLUGIN_DEVICE_AUTO;
      t20->framebuff_cnt = 3;
      t20->flags = ST20P_TX_FLAG_BLOCK_GET;
      if (s->user_ts) t20->flags |= ST20P_TX_FLAG_USER_TIMESTAMP;
      s->handle = st20p_tx_create(g.mt, t20);
      break;
    case K_RX20:
      r20->name = s->name;
      r20->priv = s;
      r20->port.payload_type = g.rx_pt;
      r20->width = g.width;
      r20->height = g.height;
      r20->fps = g.fps;
      r20->transport_fmt = ST20_FMT_YUV_422_10BIT;
      r20->output_fmt = ST_FRAME_FMT_YUV422RFC4175PG2BE10;
      r20->device = ST_PLUGIN_DEVICE_AUTO;
      r20->framebuff_cnt = 3;
      r20->flags = ST20P_RX_FLAG_BLOCK_GET;
      s->handle = st20p_rx_create(g.mt, r20);
      break;
    case K_TX30:
      t30->name = s->name;
      t30->priv = s;
      t30->port.payload_type = TX30_PT;
      t30->fmt = ST30_FMT_PCM24;
      t30->channel = 2;
      t30->sampling = ST30_SAMPLING_48K;
      t30->ptime = ST30_PTIME_1MS;
      t30->framebuff_cnt = 3;
      t30->framebuff_size = (uint32_t)st30_calculate_framebuff_size(
          t30->fmt, t30->ptime, t30->sampling, t30->channel, 10ull * 1000 * 1000, NULL);
      t30->flags = ST30P_TX_FLAG_BLOCK_GET;
      s->handle = st30p_tx_create(g.mt, t30);
      break;
    case K_RX30:
      r30->name = s->name;
      r30->priv = s;
      r30->port.payload_type = g.rx30_pt;
      r30->fmt = ST30_FMT_PCM24;
      r30->channel = 2;
      r30->sampling = ST30_SAMPLING_48K;
      r30->ptime = ST30_PTIME_1MS;
      r30->framebuff_cnt = 3;
      r30->framebuff_size = (uint32_t)st30_calculate_framebuff_size(
          r30->fmt, r30->ptime, r30->sampling, r30->channel, 10ull * 1000 * 1000, NULL);
      r30->flags = ST30P_RX_FLAG_BLOCK_GET;
      s->handle = st30p_rx_create(g.mt, r30);
      break;
  }
  if (!s->handle) {
    fprintf(stderr, "APP %s: create failed\n", s->name);
    return -EIO;
  }
  ret = bind_session(s);
  if (ret < 0) {
    fprintf(stderr, "APP %s: bind failed %d\n", s->name, ret);
    return ret;
  }
  return 0;
}

static void wake_session(struct session* s) {
  if (s->k == K_TX20) st20p_tx_wake_block(s->handle);
  if (s->k == K_RX20) st20p_rx_wake_block(s->handle);
  if (s->k == K_TX30) st30p_tx_wake_block(s->handle);
  if (s->k == K_RX30) st30p_rx_wake_block(s->handle);
}

static int free_session_handle(struct session* s) {
  int ret = 0;

  if (s->k == K_TX20) ret = st20p_tx_free(s->handle);
  if (s->k == K_RX20) ret = st20p_rx_free(s->handle);
  if (s->k == K_TX30) ret = st30p_tx_free(s->handle);
  if (s->k == K_RX30) ret = st30p_rx_free(s->handle);
  s->handle = NULL;
  return ret;
}

/* test control: "shift <session> <ms>" lines in the --cmd file, run by the main loop:
 * the RTP timestamps of a --user-ts sender go <ms> behind */
static void run_cmds(void) {
  FILE* f = fopen(g.cmd, "r");
  char line[128], verb[16], name[32];
  struct session* s;
  long ms;
  int ret;

  if (!f) return;
  while (fgets(line, sizeof(line), f)) {
    if (sscanf(line, "%15s %31s %ld", verb, name, &ms) != 3) continue;
    s = NULL;
    for (int i = 0; i < g.n; i++)
      if (!strcmp(g.s[i].name, name)) s = &g.s[i];
    ret = -ENOENT;
    if (s && !strcmp(verb, "shift") && s->user_ts) {
      s->ts_shift_ns = (int_fast64_t)ms * 1000000;
      ret = 0;
    }
    fprintf(stderr, "%.3f APP cmd: %s %s %ld -> %d\n", now_s(), verb, name, ms, ret);
  }
  (void)fclose(f);
  unlink(g.cmd);
}

static void copy_file(const char* from, const char* to) {
  char tmp[512], buf[4096];
  FILE *in, *out;
  size_t n;

  snprintf(tmp, sizeof(tmp), "%s.tmp", to);
  in = fopen(from, "r");
  out = fopen(tmp, "w");
  if (in && out) {
    while ((n = fread(buf, 1, sizeof(buf), in)) > 0) (void)fwrite(buf, 1, n, out);
  }
  if (in) (void)fclose(in);
  if (out) {
    (void)fclose(out);
    (void)rename(tmp, to);
  }
}

/* VmRSS (kB) of this process, for the growth checks of the tests */
static long rss_kb(void) {
  long kb = -1;
  char line[256];
  FILE* f = fopen("/proc/self/status", "r");

  if (f) {
    while (fgets(line, sizeof(line), f)) (void)sscanf(line, "VmRSS: %ld", &kb);
    (void)fclose(f);
  }
  return kb;
}

/* MTL's packet counts of a session: per port and, for a receiver, the unrecovered */
static void mtl_stats(struct session* s, uint64_t pkts[2], int64_t* unrecovered) {
  const struct st_rx_user_stats* rc = NULL;
  const struct st_tx_user_stats* tc = NULL;
  struct st20_rx_user_stats r20;
  struct st30_rx_user_stats r30;
  struct st20_tx_user_stats t20;
  struct st30_tx_user_stats t30;

  pkts[0] = pkts[1] = 0;
  *unrecovered = -1;
  if (!s->handle) return;
  if (s->k == K_RX20 && !st20p_rx_get_session_stats(s->handle, &r20)) rc = &r20.common;
  if (s->k == K_RX30 && !st30p_rx_get_session_stats(s->handle, &r30)) rc = &r30.common;
  if (s->k == K_TX20 && !st20p_tx_get_session_stats(s->handle, &t20)) tc = &t20.common;
  if (s->k == K_TX30 && !st30p_tx_get_session_stats(s->handle, &t30)) tc = &t30.common;
  for (int i = 0; i < 2; i++)
    pkts[i] = rc ? rc->port[i].packets : tc ? tc->port[i].packets : 0;
  if (rc) *unrecovered = (int64_t)rc->stat_pkts_unrecovered;
}

static void write_stats(void) {
  char tmp[512], tag[TAG_LEN + 1];
  struct session* s;
  uint64_t pkts[2];
  int64_t unrecovered;
  FILE* f;

  if (!g.stats) return;
  snprintf(tmp, sizeof(tmp), "%s.tmp", g.stats);
  f = fopen(tmp, "w");
  if (!f) return;
  fprintf(f, "{\"proc\":{\"rss_kb\":%ld},", rss_kb());
  fprintf(f, "\"sessions\":[");
  for (int i = 0; i < g.n; i++) {
    s = &g.s[i];
    pthread_mutex_lock(&s->tag_lock);
    snprintf(tag, sizeof(tag), "%s", s->last_tag);
    pthread_mutex_unlock(&s->tag_lock);
    mtl_stats(s, pkts, &unrecovered);
    fprintf(f,
            "%s{\"name\":\"%s\",\"frames\":%" PRIu64 ",\"tag\":\"%s\",\"lost\":%" PRIu64
            ",\"dup\":%" PRIu64 ",\"back\":%" PRIu64 ",\"pkts\":[%" PRIu64 ",%" PRIu64
            "],\"unrecovered\":%" PRId64 "}",
            i ? "," : "", s->name, (uint64_t)s->frames, tag, (uint64_t)s->lost,
            (uint64_t)s->dup, (uint64_t)s->back, pkts[0], pkts[1], unrecovered);
  }
  fprintf(f, "]}\n");
  (void)fclose(f);
  (void)rename(tmp, g.stats);
}

static void on_signal(int sig) {
  (void)sig;
  g.stop = 1;
}

static void usage(void) {
  fprintf(
      stderr,
      "usage: mtl_nmos_test_node --port P [--rport P2] [--rgateway IP] [--lcores L]\n"
      "  [--main-lcore N] [--label L] [--seed S] [--http-port N] [--host IP]\n"
      "  [--registry URL] [--nmos-cpus C] [--log-level 0-3]\n"
      "  [--rx-pt N] [--rx30-pt N] [--tx|--rx|--tx30|--rx30 NAME,IP[,PORT[,IP2]]]...\n"
      "  [--stats FILE] [--igmp FILE] [--ready FILE] [--arp-timeout S] [--cmd FILE]\n"
      "  [--queues TX,RX] [--user-ts NAME] [--phc2sys]\n");
}

static int add_spec(enum kind k, const char* spec) {
  struct session* s = &g.s[g.n];
  char buf[256];
  char* save = NULL;
  char* tok[4] = {0};
  int nt = 0;

  if (g.n >= MAX_SESSIONS) return -ENOSPC;
  memset(s, 0, sizeof(*s));
  s->idx = g.n;
  s->k = k;
  snprintf(buf, sizeof(buf), "%s", spec);
  for (char* t = strtok_r(buf, ",", &save); t && nt < 4; t = strtok_r(NULL, ",", &save))
    tok[nt++] = t;
  if (nt < 2) return -EINVAL;
  snprintf(s->name, sizeof(s->name), "%s", tok[0]);
  snprintf(s->ip[0], sizeof(s->ip[0]), "%s", tok[1]);
  s->port = nt > 2 ? (uint16_t)atoi(tok[2]) : (uint16_t)(20000 + 2 * g.n);
  if (nt > 3) snprintf(s->ip[1], sizeof(s->ip[1]), "%s", tok[3]);
  snprintf(s->last_tag, sizeof(s->last_tag), "-");
  pthread_mutex_init(&s->tag_lock, NULL);
  g.n++;
  return 0;
}

int main(int argc, char** argv) {
  struct mtl_init_params* p = &g.param;
  struct mtl_nmos_node_ops no;
  struct session* s;
  const char *a, *v;
  int nport = 0, ntx = 0, nrx = 0, bad, ret, status = 0;
  double t, last;
  FILE* f;
  char mcf[512];

  for (int i = 1; i < argc; i++) {
    a = argv[i];
    v = i + 1 < argc ? argv[i + 1] : NULL;
    bad = 0;
#define ARG(n) (!strcmp(a, n) && v && ++i)
    if (ARG("--port")) {
      snprintf(g.port[0], MTL_PORT_MAX_LEN, "%s", v);
      if (nport < 1) nport = 1;
    } else if (ARG("--rport")) {
      snprintf(g.port[1], MTL_PORT_MAX_LEN, "%s", v);
      nport = 2;
    } else if (ARG("--rgateway"))
      bad = parse_ip(v, g.rgateway);
    else if (ARG("--lcores"))
      g.lcores = v;
    else if (ARG("--main-lcore"))
      g.main_lcore = atoi(v);
    else if (ARG("--label"))
      g.label = v;
    else if (ARG("--seed"))
      g.seed = v;
    else if (ARG("--http-port"))
      g.http_port = (uint16_t)atoi(v);
    else if (ARG("--host"))
      g.host = v;
    else if (ARG("--registry"))
      g.registry = v;
    else if (ARG("--nmos-cpus"))
      g.nmos_cpus = v;
    else if (ARG("--log-level"))
      g.log_level = atoi(v);
    else if (ARG("--rx-pt"))
      g.rx_pt = (uint8_t)atoi(v);
    else if (ARG("--rx30-pt"))
      g.rx30_pt = (uint8_t)atoi(v);
    else if (ARG("--tx"))
      bad = add_spec(K_TX20, v);
    else if (ARG("--rx"))
      bad = add_spec(K_RX20, v);
    else if (ARG("--tx30"))
      bad = add_spec(K_TX30, v);
    else if (ARG("--rx30"))
      bad = add_spec(K_RX30, v);
    else if (ARG("--stats"))
      g.stats = v;
    else if (ARG("--igmp"))
      g.igmp = v;
    else if (ARG("--ready"))
      g.ready = v;
    else if (ARG("--arp-timeout"))
      g.arp_timeout = atoi(v);
    else if (ARG("--cmd"))
      g.cmd = v;
    else if (ARG("--user-ts")) {
      bad = 1;
      for (int k = 0; k < g.n; k++)
        if (!strcmp(g.s[k].name, v) && g.s[k].k == K_TX20) g.s[k].user_ts = true, bad = 0;
    } else if (ARG("--queues"))
      bad = sscanf(v, "%d,%d", &g.txq, &g.rxq) != 2 || g.txq < 0 || g.rxq < 0;
    else if (!strcmp(a, "--phc2sys"))
      g.phc2sys = true;
    else
      bad = 1;
#undef ARG
    if (bad) {
      fprintf(stderr, "bad argument '%s'\n", a);
      usage();
      return 2;
    }
  }
  if (!nport || !g.n) {
    usage();
    return 2;
  }

  (void)signal(SIGINT, on_signal);
  (void)signal(SIGTERM, on_signal);

  memset(p, 0, sizeof(*p));
  p->num_ports = (uint8_t)nport;
  for (int i = 0; i < g.n; i++)
    (g.s[i].k == K_TX20 || g.s[i].k == K_TX30) ? ntx++ : nrx++;
  for (int i = 0; i < nport; i++) {
    snprintf(p->port[i], MTL_PORT_MAX_LEN, "%s", g.port[i]);
    p->pmd[i] = mtl_pmd_by_port_name(p->port[i]);
    p->tx_queues_cnt[i] = (uint16_t)(g.txq >= 0 ? g.txq : ntx + 1);
    p->rx_queues_cnt[i] = (uint16_t)(g.rxq >= 0 ? g.rxq : nrx + 1);
  }
  /* MTL sends to a unicast destination off the subnet of a port through its gateway */
  memcpy(p->gateway[MTL_PORT_R], g.rgateway, MTL_IP_ADDR_LEN);
  /* kernel ports report no NUMA node: MTL then uses socket 0 lcores, so keep the
   * container cpuset on NUMA node 0 */
  p->flags = MTL_FLAG_DEV_AUTO_START_STOP | MTL_FLAG_BIND_NUMA;
  if (g.phc2sys) p->flags |= MTL_FLAG_PTP_ENABLE | MTL_FLAG_PHC2SYS_ENABLE;
  p->log_level = MTL_LOG_LEVEL_WARNING;
  p->lcores = (char*)g.lcores;
  if (g.main_lcore >= 0) p->main_lcore = (uint32_t)g.main_lcore;
  /* unicast destinations ARP inside update_destination, under the NMOS lock */
  p->arp_timeout_s = (uint16_t)(g.arp_timeout > 0 ? g.arp_timeout : 1);

  g.mt = mtl_init(p);
  if (!g.mt) {
    fprintf(stderr, "APP: mtl_init failed\n");
    return 1;
  }

  memset(&no, 0, sizeof(no));
  no.mt = g.mt;
  no.mtl_params = p;
  no.label = g.label ? g.label : "mtl-nmos-node";
  no.seed = g.seed;
  no.host_address = g.host;
  no.http_port = g.http_port;
  no.registry_url = g.registry;
  no.cpus = g.nmos_cpus;
  no.log_level = g.log_level <= 0   ? MTL_LOG_LEVEL_ERR
                 : g.log_level == 1 ? MTL_LOG_LEVEL_WARNING
                 : g.log_level == 2 ? MTL_LOG_LEVEL_INFO
                                    : MTL_LOG_LEVEL_DEBUG;
  no.log = app_log;
  g.node = mtl_nmos_node_create(&no);
  if (!g.node) {
    fprintf(stderr, "APP: mtl_nmos_node_create failed\n");
    mtl_uninit(g.mt);
    return 1;
  }

  for (int i = 0; i < g.n && !status; i++)
    if (create_session(&g.s[i]) < 0) status = 1;
  for (int i = 0; i < g.n && !status; i++) {
    s = &g.s[i];
    if (start_session_thread(s) < 0) {
      status = 1;
      break;
    }
    fprintf(stderr, "APP %s: %s %s:%u%s%s\n", s->name, kind_str[s->k], s->ip[0], s->port,
            s->ip[1][0] ? " + " : "", s->ip[1]);
  }
  if (status) g.stop = 1;
  if (g.ready && !g.stop) {
    f = fopen(g.ready, "w");
    if (f) (void)fclose(f);
  }

  last = now_s();
  while (!g.stop) {
    usleep(g.cmd ? CMD_LOOP_US : MAIN_LOOP_US);
    if (g.cmd) run_cmds();
    t = now_s();
    if (t - last < 1.0) continue;
    last = t;
    write_stats();
    if (g.igmp) {
      copy_file("/proc/net/igmp", g.igmp);
      snprintf(mcf, sizeof(mcf), "%s.mcf", g.igmp); /* IGMPv3 source filters */
      copy_file("/proc/net/mcfilter", mcf);
    }
  }
  fprintf(stderr, "%.3f APP: stopping\n", now_s());

  /* shutdown: app threads, NMOS bindings (unregisters), sessions, node, MTL */
  for (int i = 0; i < g.n; i++) {
    s = &g.s[i];
    if (!s->handle) continue;
    wake_session(s);
    if (s->thread_started) pthread_join(s->thread, NULL);
  }
  for (int i = 0; i < g.n; i++) {
    s = &g.s[i];
    if (!s->handle) continue;
    if (s->res) mtl_nmos_remove(s->res);
    s->res = NULL;
    free_session_handle(s);
  }
  ret = mtl_nmos_node_free(g.node);
  if (ret < 0) {
    fprintf(stderr, "APP: mtl_nmos_node_free failed %d\n", ret);
    status = 1;
  }
  mtl_uninit(g.mt);
  fprintf(stderr, "%.3f APP: exit %d\n", now_s(), status);
  return status;
}
