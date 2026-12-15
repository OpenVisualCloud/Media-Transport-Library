/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 *
 * Sample NMOS node: one st20p session (sender or receiver) under IS-04/IS-05 control.
 *
 *   mtl_nmos_node --port kernel:eth0 --host 10.0.0.5 --registry http://10.0.0.2:8010 \
 *     --seed studio-a/host-5/0 --tx 239.10.0.1:20000
 *   mtl_nmos_node --port 0000:af:01.0 --sip 192.168.96.2 --host 10.0.0.5 ... --rx
 * 239.10.0.1:20000
 *
 * The sender sends a moving bar, 1280x720p50. A controller can then connect, re-target,
 * disable and enable the session through the Connection API of the node.
 */
#include <arpa/inet.h>
#include <ctype.h>
#include <errno.h>
#include <getopt.h>
#include <inttypes.h>
#include <mtl_nmos.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

struct sample_ctx {
  mtl_handle mt;
  st20p_tx_handle tx;
  st20p_rx_handle rx;
  volatile sig_atomic_t stop;
  uint64_t frames;
};

static struct sample_ctx ctx;

static void on_signal(int sig) {
  (void)sig;
  ctx.stop = 1;
}

static void usage(void) {
  printf(
      "mtl_nmos_node --port PORT [--sip IP] --host IP --registry URL --seed SEED\n"
      "              (--tx IP:UDP | --rx IP:UDP) [--http-port N] [--nmos-cpus LIST]\n"
      "  --port       MTL port: a PCI BDF, or kernel:<interface>\n"
      "  --sip        IP of the MTL port (DPDK based ports)\n"
      "  --host       management IP the NMOS APIs listen on\n"
      "  --registry   Registration API, e.g. http://10.0.0.2:8010\n"
      "  --seed       seed of the NMOS UUIDs: unique per node, stable across restarts\n"
      "  --tx, --rx   initial destination, or group to receive, and UDP port\n"
      "  --nmos-cpus  CPU list for the NMOS threads, e.g. 2-3\n");
}

/* 1 to 65535 in decimal digits, nothing else */
static int parse_port(const char* arg, uint16_t* port) {
  char* end;
  unsigned long v;

  if (!isdigit((unsigned char)arg[0])) return -EINVAL;
  errno = 0;
  v = strtoul(arg, &end, 10);
  if (errno || *end || v < 1 || v > UINT16_MAX) return -EINVAL;
  *port = (uint16_t)v;
  return 0;
}

static int parse_endpoint(const char* arg, uint8_t ip[MTL_IP_ADDR_LEN],
                          uint16_t* udp_port) {
  char buf[64];
  char* colon;

  if (snprintf(buf, sizeof(buf), "%s", arg) >= (int)sizeof(buf)) return -EINVAL;
  colon = strchr(buf, ':');
  if (!colon) return -EINVAL;
  *colon = 0;
  return inet_pton(AF_INET, buf, ip) == 1 ? parse_port(colon + 1, udp_port) : -EINVAL;
}

static void* tx_thread(void* arg) {
  struct sample_ctx* s = arg;
  struct st_frame* frame;
  size_t line, bar;

  /* the loop does not look at the NMOS state: a disabled sender is muted inside MTL */
  while (!s->stop) {
    frame = st20p_tx_get_frame(s->tx);
    if (!frame) continue;
    line = frame->linesize[0];
    bar = line ? (s->frames * 40) % line : 0;
    memset(frame->addr[0], 0x80, frame->data_size);
    for (size_t off = bar; line && off + 40 <= frame->data_size; off += line)
      memset((uint8_t*)frame->addr[0] + off, 0xf0, 40);
    st20p_tx_put_frame(s->tx, frame);
    s->frames++;
  }
  return NULL;
}

static void* rx_thread(void* arg) {
  struct sample_ctx* s = arg;
  struct st_frame* frame;

  while (!s->stop) {
    frame = st20p_rx_get_frame(s->rx);
    if (!frame) continue;
    st20p_rx_put_frame(s->rx, frame);
    s->frames++;
  }
  return NULL;
}

int main(int argc, char** argv) {
  static const struct option opts[] = {{"port", required_argument, NULL, 'p'},
                                       {"sip", required_argument, NULL, 's'},
                                       {"host", required_argument, NULL, 'h'},
                                       {"registry", required_argument, NULL, 'r'},
                                       {"seed", required_argument, NULL, 'd'},
                                       {"tx", required_argument, NULL, 't'},
                                       {"rx", required_argument, NULL, 'x'},
                                       {"http-port", required_argument, NULL, 'n'},
                                       {"nmos-cpus", required_argument, NULL, 'c'},
                                       {0, 0, 0, 0}};
  const char *port = NULL, *sip = NULL, *host = NULL, *registry = NULL, *seed = NULL;
  const char *endpoint = NULL, *cpus = NULL;
  bool is_tx = true;
  uint16_t http_port = 0, udp_port = 0;
  uint8_t ip[MTL_IP_ADDR_LEN], sip_addr[MTL_IP_ADDR_LEN];
  int opt;
  struct mtl_init_params param;
  mtl_nmos_node_handle node;
  struct st20p_tx_ops tx_ops;
  struct st20p_rx_ops rx_ops;
  struct mtl_nmos_res_meta meta;
  mtl_nmos_res_handle res = NULL;
  pthread_t thread;
  bool running = false;

  while ((opt = getopt_long(argc, argv, "", opts, NULL)) != -1) {
    switch (opt) {
      case 'p':
        port = optarg;
        break;
      case 's':
        sip = optarg;
        break;
      case 'h':
        host = optarg;
        break;
      case 'r':
        registry = optarg;
        break;
      case 'd':
        seed = optarg;
        break;
      case 't':
      case 'x':
        endpoint = optarg;
        is_tx = opt == 't';
        break;
      case 'n':
        if (parse_port(optarg, &http_port) < 0) {
          fprintf(stderr, "--http-port: not a port number: %s\n", optarg);
          return -EINVAL;
        }
        break;
      case 'c':
        cpus = optarg;
        break;
      default:
        usage();
        return -EINVAL;
    }
  }
  if (!port || !endpoint) {
    usage();
    return -EINVAL;
  }
  if (parse_endpoint(endpoint, ip, &udp_port) < 0) {
    fprintf(stderr, "--%s: not an IPv4 address and port number: %s\n",
            is_tx ? "tx" : "rx", endpoint);
    return -EINVAL;
  }
  if (sip && inet_pton(AF_INET, sip, sip_addr) != 1) {
    fprintf(stderr, "--sip: not an IPv4 address: %s\n", sip);
    return -EINVAL;
  }

  memset(&param, 0, sizeof(param));
  param.num_ports = 1;
  snprintf(param.port[MTL_PORT_P], MTL_PORT_MAX_LEN, "%s", port);
  param.pmd[MTL_PORT_P] = mtl_pmd_by_port_name(port);
  if (sip) memcpy(param.sip_addr[MTL_PORT_P], sip_addr, MTL_IP_ADDR_LEN);
  param.tx_queues_cnt[MTL_PORT_P] = 1;
  param.rx_queues_cnt[MTL_PORT_P] = 1;
  param.flags = MTL_FLAG_BIND_NUMA | MTL_FLAG_DEV_AUTO_START_STOP;
  param.log_level = MTL_LOG_LEVEL_NOTICE;
  /* a unicast activation waits for ARP inside the NMOS node: keep the wait short */
  param.arp_timeout_s = 3;
  ctx.mt = mtl_init(&param);
  if (!ctx.mt) return -EIO;

  /* required members missing: mtl_nmos_node_create() logs which one and returns NULL */
  struct mtl_nmos_node_ops node_ops;
  memset(&node_ops, 0, sizeof(node_ops));
  node_ops.mt = ctx.mt;
  node_ops.mtl_params = &param;
  node_ops.label = "mtl-nmos-sample";
  node_ops.seed = seed;
  node_ops.host_address = host;
  node_ops.registry_url = registry;
  node_ops.http_port = http_port;
  node_ops.cpus = cpus;
  node_ops.log_level = MTL_LOG_LEVEL_INFO;
  node = mtl_nmos_node_create(&node_ops);
  if (!node) {
    mtl_uninit(ctx.mt);
    return -EIO;
  }

  if (is_tx) {
    memset(&tx_ops, 0, sizeof(tx_ops));
    tx_ops.name = "video";
    tx_ops.port.num_port = 1;
    snprintf(tx_ops.port.port[MTL_SESSION_PORT_P], MTL_PORT_MAX_LEN, "%s", port);
    memcpy(tx_ops.port.dip_addr[MTL_SESSION_PORT_P], ip, MTL_IP_ADDR_LEN);
    tx_ops.port.udp_port[MTL_SESSION_PORT_P] = udp_port;
    tx_ops.port.udp_src_port[MTL_SESSION_PORT_P] =
        udp_port; /* mtl_nmos needs it non-zero */
    tx_ops.port.payload_type = 96;
    tx_ops.width = 1280;
    tx_ops.height = 720;
    tx_ops.fps = ST_FPS_P50;
    tx_ops.input_fmt = ST_FRAME_FMT_YUV422RFC4175PG2BE10;
    tx_ops.transport_fmt = ST20_FMT_YUV_422_10BIT;
    tx_ops.device = ST_PLUGIN_DEVICE_AUTO;
    tx_ops.framebuff_cnt = 3;
    tx_ops.flags = ST20P_TX_FLAG_BLOCK_GET;
    ctx.tx = st20p_tx_create(ctx.mt, &tx_ops);
    if (ctx.tx) res = mtl_nmos_add_st20p_tx(node, ctx.tx, &tx_ops, NULL);
  } else {
    memset(&rx_ops, 0, sizeof(rx_ops));
    rx_ops.name = "video";
    rx_ops.port.num_port = 1;
    snprintf(rx_ops.port.port[MTL_SESSION_PORT_P], MTL_PORT_MAX_LEN, "%s", port);
    memcpy(rx_ops.port.ip_addr[MTL_SESSION_PORT_P], ip, MTL_IP_ADDR_LEN);
    rx_ops.port.udp_port[MTL_SESSION_PORT_P] = udp_port;
    rx_ops.port.payload_type = 96;
    rx_ops.width = 1280;
    rx_ops.height = 720;
    rx_ops.fps = ST_FPS_P50;
    rx_ops.transport_fmt = ST20_FMT_YUV_422_10BIT;
    rx_ops.output_fmt = ST_FRAME_FMT_YUV422RFC4175PG2BE10;
    rx_ops.device = ST_PLUGIN_DEVICE_AUTO;
    rx_ops.framebuff_cnt = 3;
    rx_ops.flags = ST20P_RX_FLAG_BLOCK_GET;
    ctx.rx = st20p_rx_create(ctx.mt, &rx_ops);
    /* a receiver normally waits for a controller to connect it */
    memset(&meta, 0, sizeof(meta));
    meta.start_disabled = true;
    if (ctx.rx) res = mtl_nmos_add_st20p_rx(node, ctx.rx, &rx_ops, &meta);
  }

  if (res) {
    (void)signal(SIGINT, on_signal);
    (void)signal(SIGTERM, on_signal);
    running = !pthread_create(&thread, NULL, is_tx ? tx_thread : rx_thread, &ctx);
  }
  while (running && !ctx.stop) {
    sleep(1);
    printf("%s frames %" PRIu64 "\n", is_tx ? "tx" : "rx", ctx.frames);
  }
  ctx.stop = 1;
  if (ctx.tx) st20p_tx_wake_block(ctx.tx);
  if (ctx.rx) st20p_rx_wake_block(ctx.rx);
  if (running) pthread_join(thread, NULL);

  /* order: off the node first, then free the session, then the node, then MTL */
  if (res) mtl_nmos_remove(res);
  if (ctx.tx) st20p_tx_free(ctx.tx);
  if (ctx.rx) st20p_rx_free(ctx.rx);
  mtl_nmos_node_free(node);
  mtl_uninit(ctx.mt);
  return res ? 0 : -EIO;
}
