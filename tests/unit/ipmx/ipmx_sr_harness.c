/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 */

#include <pthread.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>

/* libmtl exports the real ipmx_sr_*(), give the copies compiled here private names */
#define ipmx_sr_tx_init ut_sr_tx_init
#define ipmx_sr_tx_uinit ut_sr_tx_uinit
#define ipmx_sr_tx_frame_start ut_sr_tx_frame_start
#define ipmx_sr_tx_pending_prepare ut_sr_tx_pending_prepare
#define ipmx_sr_tx_pending_done ut_sr_tx_pending_done
#define ipmx_sr_stat_log ut_sr_stat_log
#define ipmx_sr_stat_take ut_sr_stat_take
#define ipmx_sr_tx_set_block_version ut_sr_tx_set_block_version
#define ipmx_sr_tx_get_info ut_sr_tx_get_info
#define ipmx_sr_tx_set_ts_refclk ut_sr_tx_set_ts_refclk
#define ipmx_sr_tx_get_sdp ut_sr_tx_get_sdp
#define ipmx_desc_init ut_desc_init
#define ipmx_desc_refresh ut_desc_refresh
#define ipmx_desc_set_version ut_desc_set_version
#define ipmx_desc_set_app_clock ut_desc_set_app_clock
#define ipmx_desc_get_info ut_desc_get_info
#define ipmx_desc_sdp_media ut_desc_sdp_media

#undef MTL_HAS_USDT
#include "common/ut_common.h"
#include "ipmx/ipmx.h"
#include "ipmx/ipmx_info.h"
#include "ipmx/ipmx_sr.h"
#include "ipmx/ipmx_sr_harness.h"
#include "mt_main.h"
#include "st2110/pipeline/st20_pipeline_tx.h"
#include "st2110/pipeline/st22_pipeline_tx.h"
#include "st2110/st_tx_video_session.h"

#define UT_SR_WIRE_MAX (512)
#define UT_SR_HELD_MAX (128)

struct ut_sr_ctx {
  struct mtl_main_impl impl;
  struct st_tx_video_sessions_mgr mgr;
  struct st_tx_video_session_impl session;
  struct st_tx_video_session_handle_impl handle;
  struct st20p_tx_ctx pipeline;
  struct st22_tx_video_session_handle_impl st22_handle;
  struct st22p_tx_ctx st22p;
  struct st22_tx_video_info st22_info;
  int queue_tag[MTL_SESSION_PORT_MAX]; /* s->queue[] identity for the burst mock */
  struct rte_mempool* pkt_pool;
  uint64_t now;
  bool refuse[MTL_SESSION_PORT_MAX][UT_SR_WIRE_PKT + 1];
  bool hold;
  struct rte_mbuf* held[UT_SR_HELD_MAX];
  int held_num;
  struct ut_sr_wire wire[UT_SR_WIRE_MAX];
  int wire_num;
  int burst_num;
  uint8_t last_sr[UT_SR_PKT_MAX];
  uint16_t last_sr_len;
  uint8_t last_port_sr[MTL_SESSION_PORT_MAX][UT_SR_PKT_MAX];
  uint16_t last_port_sr_len[MTL_SESSION_PORT_MAX];
  char pool_name[MTL_SESSION_PORT_MAX][RTE_MEMPOOL_NAMESIZE];
  struct mt_ptp_impl ptp;
  struct rte_mempool* blocker;
};

/* mt_txq_burst() and mt_get_tsc() have no private context argument */
static struct ut_sr_ctx* ut_sr_active_ctx;

static struct rte_mempool* ut_sr_leg_pool(const struct ipmx_sr_tx* sr, int s_port) {
  return sr->leg[s_port].pool;
}

static const struct ipmx_sr_stat* ut_sr_leg_stat(const struct ipmx_sr_tx* sr,
                                                 int s_port) {
  return &sr->leg[s_port].stat;
}

static bool ut_sr_is_sr(const struct st_tx_video_session_impl* s, struct rte_mbuf* m) {
  if (!s->ipmx_sr) return false;
  for (int i = 0; i < s->ops.num_port; i++)
    if (m->pool == ut_sr_leg_pool(s->ipmx_sr, i)) return true;
  return false;
}

static uint16_t ut_sr_txq_burst(struct mt_txq_entry* entry, struct rte_mbuf** tx_pkts,
                                uint16_t nb_pkts) {
  struct ut_sr_ctx* ctx = ut_sr_active_ctx;
  struct st_tx_video_session_impl* s = &ctx->session;
  int port = entry == (struct mt_txq_entry*)&ctx->queue_tag[MTL_SESSION_PORT_R]
                 ? MTL_SESSION_PORT_R
                 : MTL_SESSION_PORT_P;
  struct mt_interface* inf = mt_if(&ctx->impl, s->port_maps[port]);
  int burst = ctx->burst_num++;

  for (uint16_t i = 0; i < nb_pkts; i++) {
    struct rte_mbuf* m = tx_pkts[i];
    struct ut_sr_wire* w = &ctx->wire[ctx->wire_num % UT_SR_WIRE_MAX];
    bool sr = ut_sr_is_sr(s, m);
    enum ut_sr_wire_kind kind =
        sr ? UT_SR_WIRE_SR : (m->pool == ctx->pkt_pool ? UT_SR_WIRE_PKT : UT_SR_WIRE_PAD);

    if (ctx->refuse[port][kind]) return i;

    ctx->wire_num++;
    memset(w, 0, sizeof(*w));
    w->port = port;
    w->len = m->pkt_len;
    w->burst = burst;
    w->kind = kind;
    if (w->kind == UT_SR_WIRE_PKT) w->pkt_idx = st_tx_mbuf_get_idx(m);
    w->launch = inf->tx_launch_time_flag && (m->ol_flags & inf->tx_launch_time_flag);
    if (w->launch)
      w->launch_time = *RTE_MBUF_DYNFIELD(m, inf->tx_dynfield_offset, uint64_t*);
    if (sr) {
      ctx->last_sr_len = RTE_MIN(m->pkt_len, UT_SR_PKT_MAX);
      memcpy(ctx->last_sr, rte_pktmbuf_mtod(m, uint8_t*), ctx->last_sr_len);
      ctx->last_port_sr_len[port] = ctx->last_sr_len;
      memcpy(ctx->last_port_sr[port], ctx->last_sr, ctx->last_sr_len);
      if (ctx->hold && ctx->held_num < UT_SR_HELD_MAX) {
        ctx->held[ctx->held_num++] = m;
        continue;
      }
    }
    rte_pktmbuf_free(m);
  }
  return nb_pkts;
}

static uint64_t ut_sr_tsc(struct mtl_main_impl* impl) {
  return ((struct ut_sr_ctx*)impl)->now; /* impl is ctx's first member */
}

static uint64_t ut_sr_ptp(struct mtl_main_impl* impl, enum mtl_port port) {
  MTL_MAY_UNUSED(port);
  return ((struct ut_sr_ctx*)impl)->now;
}

/* the transmitter externals too */
#define st_video_trs_select_pacing_burst ut_sr_select_pacing_burst
#define st_video_transmitter_init ut_sr_transmitter_init
#define st_video_transmitter_uinit ut_sr_transmitter_uinit
#define mt_txq_burst ut_sr_txq_burst
#define mt_get_tsc ut_sr_tsc
#define mt_get_ptp_time ut_sr_ptp
#include "ipmx/ipmx_desc.c"
#include "ipmx/ipmx_sr.c"
#include "st2110/st_video_transmitter.c"
#undef mt_get_ptp_time
#undef mt_get_tsc
#undef mt_txq_burst

int ut_sr_init(void) {
  return ut_eal_init();
}

static struct rte_mbuf* ut_sr_pad(uint16_t len) {
  struct rte_mbuf* pad = rte_pktmbuf_alloc(ut_pool());
  if (pad && !rte_pktmbuf_append(pad, len)) {
    rte_pktmbuf_free(pad);
    return NULL;
  }
  return pad;
}

static void ut_sr_free_pads(struct st_tx_video_session_impl* s) {
  rte_pktmbuf_free(s->pad[MTL_SESSION_PORT_P][ST20_PKT_TYPE_NORMAL]);
  s->pad[MTL_SESSION_PORT_P][ST20_PKT_TYPE_NORMAL] = NULL;
  for (int j = 0; j < ST_TX_VIDEO_RL_TRIM_PAD_MAX; j++) {
    rte_pktmbuf_free(s->trim_pad[MTL_SESSION_PORT_P][j]);
    s->trim_pad[MTL_SESSION_PORT_P][j] = NULL;
  }
  rte_pktmbuf_free(s->pre_arm_pad[MTL_SESSION_PORT_P]);
  s->pre_arm_pad[MTL_SESSION_PORT_P] = NULL;
}

ut_sr_ctx* ut_sr_create(const uint8_t sip[4], uint32_t ssrc, uint16_t media_dst_port) {
  static const uint8_t dip[MTL_IP_ADDR_LEN] = {239, 0, 0, 1};
  static const uint8_t dmac[RTE_ETHER_ADDR_LEN] = {0x01, 0x00, 0x5e, 0x00, 0x00, 0x01};
  static const uint8_t smac[RTE_ETHER_ADDR_LEN] = {0x02, 0x00, 0x00, 0x00, 0x00, 0x01};
  static int create_idx;
  char name[32];
  ut_sr_ctx* ctx = calloc(1, sizeof(*ctx));
  if (!ctx) return NULL;

  struct st_tx_video_session_impl* s = &ctx->session;
  snprintf(name, sizeof(name), "ut_sr_pkt_%d", create_idx);
  ctx->pkt_pool =
      rte_pktmbuf_pool_create(name, 64, 0, sizeof(struct mt_muf_priv_data),
                              RTE_MBUF_DEFAULT_BUF_SIZE, (int)rte_socket_id());
  snprintf(name, sizeof(name), "ut_sr_ring_%d", create_idx++);
  s->ring[MTL_SESSION_PORT_P] = ut_ring_create(name, 8);
  s->pad[MTL_SESSION_PORT_P][ST20_PKT_TYPE_NORMAL] = ut_sr_pad(UT_SR_PAD_SIZE);
  if (!ctx->pkt_pool || !s->ring[MTL_SESSION_PORT_P] ||
      !s->pad[MTL_SESSION_PORT_P][ST20_PKT_TYPE_NORMAL]) {
    ut_sr_destroy(ctx);
    return NULL;
  }

  ctx->impl.type = MT_HANDLE_MAIN;
  ctx->impl.inf[MTL_PORT_P].socket_id = (int)rte_socket_id();
  ctx->impl.inf[MTL_PORT_P].nb_tx_desc = 64;
  /* mt_macaddr_get() reads k_mac_addr, no ethdev */
  ctx->impl.inf[MTL_PORT_P].drv_info.flags = MT_DRV_F_NOT_DPDK_PMD;
  memcpy(ctx->impl.inf[MTL_PORT_P].k_mac_addr.addr_bytes, smac, sizeof(smac));
  ctx->mgr.parent = &ctx->impl;
  ctx->mgr.sessions[0] = s;
  mt_sch_dp_slot_init(&ctx->mgr.dp_slot);
  atomic_store(&mt_sch_instance(&ctx->impl, 0)->qs_seen, UINT64_MAX); /* offline */

  s->impl = &ctx->impl;
  s->mgr = &ctx->mgr;
  ctx->handle.type = MT_HANDLE_TX_VIDEO;
  ctx->handle.impl = s;
  ctx->pipeline.type = MT_ST20_HANDLE_PIPELINE_TX;
  ctx->pipeline.transport = &ctx->handle;
  s->socket_id = (int)rte_socket_id();
  s->ops.num_port = 1;
  s->ops.flags = ST20_TX_FLAG_IPMX;
  s->port_maps[MTL_SESSION_PORT_P] = MTL_PORT_P;
  s->eth_ipv4_cksum_offload[MTL_SESSION_PORT_P] = false;
  st_get_fps_timing(ST_FPS_P59_94, &s->fps_tm);
  s->bulk = 1;
  s->ops.width = 1920;
  s->ops.height = 1080;
  s->ops.fmt = ST20_FMT_YUV_422_10BIT;
  s->ops.packing = ST20_PACKING_BPM;
  s->ops.fps = ST_FPS_P59_94;
  s->tx_hang_detect_time_thresh = NS_PER_S;
  for (int i = 0; i < MTL_SESSION_PORT_MAX; i++)
    s->queue[i] = (struct mt_txq_entry*)&ctx->queue_tag[i];

  struct st_rfc4175_video_hdr* hdr = &s->s_hdr[MTL_SESSION_PORT_P];
  memcpy(mt_eth_d_addr(&hdr->eth)->addr_bytes, dmac, sizeof(dmac));
  memcpy(mt_eth_s_addr(&hdr->eth)->addr_bytes, smac, sizeof(smac));
  hdr->eth.ether_type = htons(RTE_ETHER_TYPE_IPV4);
  hdr->ipv4.version_ihl = (4 << 4) | (sizeof(struct rte_ipv4_hdr) / 4);
  hdr->ipv4.time_to_live = 64;
  hdr->ipv4.type_of_service = IPMX_VIDEO_IPV4_TOS;
  hdr->ipv4.fragment_offset = MT_IP_DONT_FRAGMENT_FLAG;
  hdr->ipv4.next_proto_id = IPPROTO_UDP;
  memcpy(&hdr->ipv4.src_addr, sip, MTL_IP_ADDR_LEN);
  memcpy(&hdr->ipv4.dst_addr, dip, MTL_IP_ADDR_LEN);
  hdr->udp.src_port = htons(media_dst_port);
  hdr->udp.dst_port = htons(media_dst_port);
  hdr->rtp.base.version = ST_RVRTP_VERSION_2;
  hdr->rtp.base.ssrc = htonl(ssrc);

  s->st20_total_pkts = 10;
  s->st20_pkt_info[ST20_PKT_TYPE_NORMAL].size =
      sizeof(struct st_rfc4175_video_hdr) + 1200;
  s->st20_pkt_info[ST20_PKT_TYPE_NORMAL].number = 10;
  return ctx;
}

void ut_sr_destroy(ut_sr_ctx* ctx) {
  struct st_tx_video_session_impl* s;

  if (!ctx) return;
  s = &ctx->session;
  st_tx_video_transmitter_state_cleanup(s);
  if (s->ring[MTL_SESSION_PORT_P]) {
    ut_ring_drain(s->ring[MTL_SESSION_PORT_P]);
    rte_ring_free(s->ring[MTL_SESSION_PORT_P]);
  }
  ut_sr_free_pads(s);
  ut_sr_flush(ctx);
  ut_sr_detach(ctx);
  /* the pools ipmx_sr_tx_uinit() had to leave behind */
  for (int i = 0; i < MTL_SESSION_PORT_MAX; i++) {
    struct rte_mempool* pool;

    if (!ctx->pool_name[i][0]) continue;
    pool = rte_mempool_lookup(ctx->pool_name[i]);
    if (pool) rte_mempool_free(pool);
  }
  if (ctx->blocker) rte_mempool_free(ctx->blocker);
  if (ctx->pkt_pool) rte_mempool_free(ctx->pkt_pool);
  free(ctx);
}

void ut_sr_set_redundant(ut_sr_ctx* ctx, const uint8_t sip[4], const uint8_t dip[4],
                         uint16_t media_dst_port) {
  static const uint8_t smac[RTE_ETHER_ADDR_LEN] = {0x02, 0x00, 0x00, 0x00, 0x00, 0x02};
  struct st_tx_video_session_impl* s = &ctx->session;
  struct st_rfc4175_video_hdr* hdr = &s->s_hdr[MTL_SESSION_PORT_R];

  ctx->impl.inf[MTL_PORT_R].socket_id = (int)rte_socket_id();
  ctx->impl.inf[MTL_PORT_R].nb_tx_desc = 64;
  ctx->impl.inf[MTL_PORT_R].drv_info.flags = MT_DRV_F_NOT_DPDK_PMD;
  memcpy(ctx->impl.inf[MTL_PORT_R].k_mac_addr.addr_bytes, smac, sizeof(smac));
  s->ops.num_port = 2;
  s->port_maps[MTL_SESSION_PORT_R] = MTL_PORT_R;
  s->eth_ipv4_cksum_offload[MTL_SESSION_PORT_R] = false;
  memcpy(hdr, &s->s_hdr[MTL_SESSION_PORT_P], sizeof(*hdr));
  memcpy(mt_eth_s_addr(&hdr->eth)->addr_bytes, smac, sizeof(smac));
  memcpy(&hdr->ipv4.src_addr, sip, MTL_IP_ADDR_LEN);
  ut_sr_set_dest(ctx, MTL_SESSION_PORT_R, dip, media_dst_port);
}

void ut_sr_set_dest(ut_sr_ctx* ctx, int s_port, const uint8_t dip[4],
                    uint16_t media_dst_port) {
  struct st_rfc4175_video_hdr* hdr = &ctx->session.s_hdr[s_port];

  memcpy(&hdr->ipv4.dst_addr, dip, MTL_IP_ADDR_LEN);
  hdr->udp.src_port = htons(media_dst_port);
  hdr->udp.dst_port = htons(media_dst_port);
}

int ut_sr_set_st22(ut_sr_ctx* ctx, enum st20_fmt fmt, size_t codestream_max,
                   uint32_t pkt_len) {
  struct st_tx_video_session_impl* s = &ctx->session;
  uint32_t frame_max = sizeof(struct st22_boxes) + codestream_max;

  s->s_type = MT_ST22_HANDLE_TX_VIDEO;
  s->st22_info = &ctx->st22_info;
  s->st22_box_hdr_length = sizeof(struct st22_boxes);
  s->st22_codestream_size = codestream_max;
  s->st20_pkt_len = pkt_len;
  s->st20_total_pkts = (int)((frame_max + pkt_len - 1) / pkt_len);
  ut_sr_set_st22_tk(ctx, true, false);
  ctx->st22_handle.type = MT_ST22_HANDLE_TX_VIDEO;
  ctx->st22_handle.impl = s;
  ctx->st22p.type = MT_ST22_HANDLE_PIPELINE_TX;
  ctx->st22p.transport = &ctx->st22_handle;
  return ipmx_jxs_boxes_fill(&ctx->st22_info.st22_boxes, fmt, s->ops.width, s->ops.height,
                             s->ops.fps, codestream_max);
}

void ut_sr_set_st22_tk(ut_sr_ctx* ctx, bool t, bool k) {
  for (int i = 0; i < MTL_SESSION_PORT_MAX; i++) {
    ctx->st22_info.rtp_hdr[i].trans_order = t;
    ctx->st22_info.rtp_hdr[i].kmode = k;
  }
}

uint16_t ut_sr_st22_box_plev(const ut_sr_ctx* ctx) {
  return ntohs(ctx->st22_info.st22_boxes.jpvs.jxpl.plev);
}

void ut_sr_set_port_stats(ut_sr_ctx* ctx, int s_port, uint64_t packets, uint64_t bytes) {
  ctx->session.port_user_stats.common.port[s_port].packets = packets;
  ctx->session.port_user_stats.common.port[s_port].bytes = bytes;
}

/* a wrong type on the handle the call takes, the pipeline or its transport */
static void ut_sr_st22_handle_types(ut_sr_ctx* ctx, bool pipeline, bool valid_handle) {
  ctx->st22_handle.type =
      valid_handle || pipeline ? MT_ST22_HANDLE_TX_VIDEO : MT_HANDLE_TX_VIDEO;
  ctx->st22p.type =
      valid_handle || !pipeline ? MT_ST22_HANDLE_PIPELINE_TX : MT_ST20_HANDLE_PIPELINE_TX;
}

int ut_sr_api_st22_set_block_version(ut_sr_ctx* ctx, bool pipeline, bool valid_handle,
                                     uint8_t version) {
  int ret;

  ut_sr_st22_handle_types(ctx, pipeline, valid_handle);
  ret = pipeline ? ipmx_st22p_tx_set_block_version(&ctx->st22p, version)
                 : ipmx_st22_tx_set_block_version(&ctx->st22_handle, version);
  ut_sr_st22_handle_types(ctx, pipeline, true);
  return ret;
}

int ut_sr_api_st22_set_ts_refclk(ut_sr_ctx* ctx, bool pipeline, bool valid_handle,
                                 const char* ts_refclk) {
  int ret;

  ut_sr_st22_handle_types(ctx, pipeline, valid_handle);
  ret = pipeline ? ipmx_st22p_tx_set_ts_refclk(&ctx->st22p, ts_refclk)
                 : ipmx_st22_tx_set_ts_refclk(&ctx->st22_handle, ts_refclk);
  ut_sr_st22_handle_types(ctx, pipeline, true);
  return ret;
}

int ut_sr_api_st22_get_info(ut_sr_ctx* ctx, bool pipeline, bool valid_handle,
                            struct ipmx_tx_info* info, size_t size) {
  int ret;

  ut_sr_st22_handle_types(ctx, pipeline, valid_handle);
  ret = pipeline ? ipmx_st22p_tx_get_info(&ctx->st22p, info, size)
                 : ipmx_st22_tx_get_info(&ctx->st22_handle, info, size);
  ut_sr_st22_handle_types(ctx, pipeline, true);
  return ret;
}

int ut_sr_api_st22_get_sdp(ut_sr_ctx* ctx, bool pipeline, bool valid_handle, char* buf,
                           size_t len) {
  int ret;

  ut_sr_st22_handle_types(ctx, pipeline, valid_handle);
  ret = pipeline ? ipmx_st22p_tx_get_sdp(&ctx->st22p, buf, len)
                 : ipmx_st22_tx_get_sdp(&ctx->st22_handle, buf, len);
  ut_sr_st22_handle_types(ctx, pipeline, true);
  return ret;
}

void ut_sr_set_recovery_idx(ut_sr_ctx* ctx, int recovery_idx) {
  ctx->session.recovery_idx = recovery_idx;
}

int ut_sr_block_pool(ut_sr_ctx* ctx, int s_port) {
  int mempool_idx = ctx->impl.mempool_idx;
  char name[RTE_MEMPOOL_NAMESIZE];
  int ret = ut_sr_attach(ctx);

  /* a trial attach learns the name; the rewound mempool_idx makes attach reuse it */
  if (ret) return ret;
  snprintf(name, sizeof(name), "%s", ctx->pool_name[s_port]);
  ut_sr_detach(ctx);
  memset(ctx->pool_name, 0, sizeof(ctx->pool_name));
  ctx->impl.mempool_idx = mempool_idx;
  ctx->blocker = rte_pktmbuf_pool_create(name, 1, 0, 0, 64, (int)rte_socket_id());
  return ctx->blocker ? 0 : -ENOMEM;
}

void ut_sr_set_frame_pkts(ut_sr_ctx* ctx, uint32_t total_pkts) {
  ctx->session.st20_total_pkts = (int)total_pkts;
}

int ut_sr_set_video(ut_sr_ctx* ctx, enum st20_fmt fmt, uint32_t width, uint32_t height,
                    enum st20_packing packing, enum st_fps fps) {
  struct st_tx_video_session_impl* s = &ctx->session;

  s->ops.fmt = fmt;
  s->ops.width = width;
  s->ops.height = height;
  s->ops.packing = packing;
  s->ops.fps = fps;
  return st_get_fps_timing(fps, &s->fps_tm);
}

void ut_sr_set_mac(ut_sr_ctx* ctx, const uint8_t mac[6]) {
  memcpy(ctx->impl.inf[MTL_PORT_P].k_mac_addr.addr_bytes, mac, RTE_ETHER_ADDR_LEN);
}

int ut_sr_video_info(ut_sr_ctx* ctx, struct ipmx_tx_info* info) {
  memset(info, 0, sizeof(*info));
  return ipmx_desc_tx_info(info, &ctx->impl, ctx->session.port_maps[MTL_SESSION_PORT_P],
                           &ctx->session);
}

int ut_sr_set_block_version(ut_sr_ctx* ctx, uint8_t version) {
  return ut_sr_tx_set_block_version(&ctx->session, version);
}

int ut_sr_set_ts_refclk(ut_sr_ctx* ctx, const char* ts_refclk) {
  return ut_sr_tx_set_ts_refclk(&ctx->session, ts_refclk);
}

void ut_sr_set_ts_refclk_begin(ut_sr_ctx* ctx, const char* ts_refclk) {
  struct ipmx_desc* desc = &ctx->session.ipmx_sr->desc;

  rte_seqcount_write_begin(&desc->app_seq);
  memset(desc->app_refclk, 0, sizeof(desc->app_refclk));
  memcpy(desc->app_refclk, ts_refclk, strlen(ts_refclk));
}

void ut_sr_set_ts_refclk_end(ut_sr_ctx* ctx) {
  rte_seqcount_write_end(&ctx->session.ipmx_sr->desc.app_seq);
}

int ut_sr_get_info(ut_sr_ctx* ctx, struct ipmx_tx_info* info) {
  return ut_sr_tx_get_info(&ctx->session, info);
}

int ut_sr_get_sdp(ut_sr_ctx* ctx, char* buf, size_t len) {
  return ut_sr_tx_get_sdp(&ctx->session, buf, len);
}

struct ut_sr_watchdog {
  rte_spinlock_t* lock;
  atomic_bool done;
};

/* Frees the lock a spinning call waits on after 1 s, so the case fails, not hangs. */
static void* ut_sr_watchdog_thread(void* arg) {
  struct ut_sr_watchdog* w = arg;
  uint64_t end = rte_get_tsc_cycles() + rte_get_tsc_hz();

  while (!atomic_load(&w->done) && rte_get_tsc_cycles() < end) rte_pause();
  if (!atomic_load(&w->done)) rte_spinlock_unlock(w->lock);
  return NULL;
}

int ut_sr_get_sdp_in_callback(ut_sr_ctx* ctx, bool held, char* buf, size_t len,
                              bool* still_held) {
  struct mtl_sch_impl* sch = mt_sch_instance(&ctx->impl, 0);
  struct ut_sr_watchdog w = {.lock = &ctx->mgr.mutex[0]};
  pthread_t watchdog;
  int ret;

  sch->t_pid = rte_gettid(); /* the caller plays the scheduler thread, mid-pass */
  atomic_store(&ctx->mgr.dp_slot.idx, 0);
  if (held) rte_spinlock_lock(w.lock); /* a writer waiting for this pass */
  ret = -pthread_create(&watchdog, NULL, ut_sr_watchdog_thread, &w);
  if (!ret) {
    ret = ut_sr_tx_get_sdp(&ctx->session, buf, len);
    if (still_held) *still_held = rte_spinlock_is_locked(w.lock);
    atomic_store(&w.done, true);
    pthread_join(watchdog, NULL);
  }
  if (rte_spinlock_is_locked(w.lock)) rte_spinlock_unlock(w.lock);
  atomic_store(&ctx->mgr.dp_slot.idx, -1);
  sch->t_pid = 0;
  return ret;
}

int ut_sr_api_get_info(ut_sr_ctx* ctx, bool pipeline, struct ipmx_tx_info* info,
                       size_t size) {
  return pipeline ? ipmx_st20p_tx_get_info(&ctx->pipeline, info, size)
                  : ipmx_st20_tx_get_info(&ctx->handle, info, size);
}

void ut_sr_leave_slot(ut_sr_ctx* ctx) {
  ctx->mgr.sessions[0] = NULL;
}

int ut_sr_api_get_sdp(ut_sr_ctx* ctx, bool pipeline, bool valid_handle, char* buf,
                      size_t len) {
  int ret;

  if (pipeline) {
    ctx->pipeline.type =
        valid_handle ? MT_ST20_HANDLE_PIPELINE_TX : MT_ST20_HANDLE_PIPELINE_RX;
    ret = ipmx_st20p_tx_get_sdp(&ctx->pipeline, buf, len);
    ctx->pipeline.type = MT_ST20_HANDLE_PIPELINE_TX;
  } else {
    ctx->handle.type = valid_handle ? MT_HANDLE_TX_VIDEO : MT_HANDLE_RX_VIDEO;
    ret = ipmx_st20_tx_get_sdp(&ctx->handle, buf, len);
    ctx->handle.type = MT_HANDLE_TX_VIDEO;
  }
  return ret;
}

void ut_sr_set_name(ut_sr_ctx* ctx, const char* name) {
  snprintf(ctx->session.ops_name, sizeof(ctx->session.ops_name), "%s", name);
}

void ut_sr_set_pacing(ut_sr_ctx* ctx, enum st21_pacing pacing) {
  ctx->session.ops.pacing = pacing;
}

void ut_sr_set_payload_type(ut_sr_ctx* ctx, int s_port, uint8_t payload_type) {
  ctx->session.s_hdr[s_port].rtp.base.payload_type = payload_type;
}

void ut_sr_set_ptp(ut_sr_ctx* ctx, const struct ut_sr_ptp* state) {
  struct mt_ptp_impl* ptp = &ctx->ptp;

  ctx->impl.ptp[MTL_PORT_P] = state ? ptp : NULL;
  if (!state) return;
  if (state->ptp_service)
    ctx->impl.user_para.flags |= MTL_FLAG_PTP_ENABLE;
  else
    ctx->impl.user_para.flags &= ~MTL_FLAG_PTP_ENABLE;
  ptp->active = state->active;
  ptp->connected = state->connected;
  ptp->locked = state->connected;
  ptp->master_initialized = state->announce_ns != 0;
  atomic_store(&ptp->master_gm_id, state->gm_id);
  atomic_store(&ptp->master_domain, state->domain);
  atomic_store(&ptp->master_log_announce_interval, state->log_announce_interval);
  atomic_store(&ptp->master_announce_ns, state->announce_ns);
}

void ut_sr_ptp_announce_begin(ut_sr_ctx* ctx, uint64_t gm_id, uint8_t domain,
                              uint64_t announce_ns) {
  struct mt_ptp_impl* ptp = &ctx->ptp;

  rte_seqcount_write_begin(&ptp->master_announce_seq);
  atomic_store_explicit(&ptp->master_gm_id, gm_id, memory_order_relaxed);
  atomic_store_explicit(&ptp->master_domain, domain, memory_order_relaxed);
  atomic_store_explicit(&ptp->master_announce_ns, announce_ns, memory_order_relaxed);
}

void ut_sr_ptp_announce_end(ut_sr_ctx* ctx) {
  rte_seqcount_write_end(&ctx->ptp.master_announce_seq);
}

static uint64_t ut_sr_user_ptp_time(void* priv) {
  MTL_MAY_UNUSED(priv);
  return 0;
}

void ut_sr_set_ptp_source(ut_sr_ctx* ctx, bool tsc, bool user_fn) {
  struct mtl_init_params* p = &ctx->impl.user_para;

  if (tsc)
    p->flags |= MTL_FLAG_PTP_SOURCE_TSC;
  else
    p->flags &= ~MTL_FLAG_PTP_SOURCE_TSC;
  p->ptp_get_time_fn = user_fn ? ut_sr_user_ptp_time : NULL;
}

int ut_sr_attach(ut_sr_ctx* ctx) {
  int ret = ut_sr_tx_init(&ctx->impl, &ctx->session);
  if (ret || !ctx->session.ipmx_sr) return ret;
  for (int i = 0; i < MTL_SESSION_PORT_MAX && i < ctx->session.ops.num_port; i++)
    snprintf(ctx->pool_name[i], sizeof(ctx->pool_name[i]), "%s",
             ut_sr_leg_pool(ctx->session.ipmx_sr, i)->name);
  return 0;
}

void ut_sr_detach(ut_sr_ctx* ctx) {
  ut_sr_tx_uinit(&ctx->session);
}

bool ut_sr_attached(const ut_sr_ctx* ctx) {
  return ctx->session.ipmx_sr != NULL;
}

uint16_t ut_sr_build(ut_sr_ctx* ctx, uint8_t* rtcp, uint64_t tai_ns, uint32_t rtp_ts) {
  const struct ipmx_sr_tx* sr = ctx->session.ipmx_sr;
  const struct ipmx_sr_leg* leg = &sr->leg[MTL_SESSION_PORT_P];
  const struct ipmx_rtcp_report report = {
      .ssrc = ntohl(leg->media_hdr->rtp.base.ssrc),
      .tai_ns = tai_ns,
      .rtp_ts = rtp_ts,
      .info_block = sr->desc.info_block,
      .info_block_len = sr->desc.info_block_len,
      .cname = leg->cname,
  };

  return ipmx_rtcp_build(&report, rtcp);
}

static struct rte_mbuf* ut_sr_pkt(ut_sr_ctx* ctx, int s_port, uint32_t pkt_idx,
                                  uint32_t rtp_ts, uint64_t target) {
  struct rte_mbuf* m = rte_pktmbuf_alloc(ctx->pkt_pool);
  struct mt_interface* inf;
  struct st_rfc4175_video_hdr* hdr;

  if (!m) return NULL;
  RTE_BUILD_BUG_ON(sizeof(*hdr) != UT_SR_MEDIA_PKT_LEN);
  hdr = (struct st_rfc4175_video_hdr*)rte_pktmbuf_append(m, sizeof(*hdr));
  memcpy(hdr, &ctx->session.s_hdr[s_port], sizeof(*hdr));
  hdr->rtp.base.tmstamp = htonl(rtp_ts);
  st_tx_mbuf_set_idx(m, pkt_idx);
  st_tx_mbuf_set_tsc(m, target);
  st_tx_mbuf_set_ptp(m, target);
  st_tx_mbuf_set_priv(m, NULL);
  inf = mt_if(&ctx->impl, ctx->session.port_maps[s_port]);
  if (inf->tx_launch_time_flag) {
    m->ol_flags |= inf->tx_launch_time_flag;
    *RTE_MBUF_DYNFIELD(m, inf->tx_dynfield_offset, uint64_t*) = target;
  }
  return m;
}

void ut_sr_dequeue(ut_sr_ctx* ctx, int s_port, uint64_t ptp_ns, uint32_t rtp_ts,
                   bool late) {
  struct rte_mbuf* pkt0 = ut_sr_pkt(ctx, s_port, 0, rtp_ts, ptp_ns);
  if (!pkt0) return;
  ut_sr_tx_frame_start(&ctx->session, s_port, pkt0, late);
  rte_pktmbuf_free(pkt0);
}

int ut_sr_burst_pkt0(ut_sr_ctx* ctx, int s_port, uint64_t ptp_ns, uint32_t rtp_ts) {
  struct rte_mbuf* pkt0 = ut_sr_pkt(ctx, s_port, 0, rtp_ts, ptp_ns);
  uint16_t tx;
  if (!pkt0) return -ENOMEM;

  ut_sr_active_ctx = ctx;
  tx = video_trs_xmit(&ctx->impl, &ctx->session, s_port, &pkt0, 1);
  ut_sr_active_ctx = NULL;
  if (!tx) rte_pktmbuf_free(pkt0);
  return tx;
}

int ut_sr_burst_empty(ut_sr_ctx* ctx, uint64_t ptp_ns, uint32_t rtp_ts) {
  struct rte_mbuf* pkt0 = ut_sr_pkt(ctx, MTL_SESSION_PORT_P, 0, rtp_ts, ptp_ns);
  uint16_t tx;
  if (!pkt0) return -ENOMEM;

  ut_sr_active_ctx = ctx;
  tx = video_trs_xmit(&ctx->impl, &ctx->session, MTL_SESSION_PORT_P, &pkt0, 0);
  ut_sr_active_ctx = NULL;
  rte_pktmbuf_free(pkt0);
  return tx;
}

void ut_sr_frame(ut_sr_ctx* ctx, int s_port, uint64_t ptp_ns, uint32_t rtp_ts,
                 bool late) {
  ut_sr_dequeue(ctx, s_port, ptp_ns, rtp_ts, late);
  ut_sr_burst_pkt0(ctx, s_port, ptp_ns, rtp_ts);
}

void ut_sr_set_refuse(ut_sr_ctx* ctx, enum ut_sr_wire_kind kind, bool refuse) {
  for (int i = 0; i < MTL_SESSION_PORT_MAX; i++) ctx->refuse[i][kind] = refuse;
}

void ut_sr_set_refuse_port(ut_sr_ctx* ctx, int s_port, enum ut_sr_wire_kind kind,
                           bool refuse) {
  ctx->refuse[s_port][kind] = refuse;
}

void ut_sr_drain_pool(ut_sr_ctx* ctx, int s_port) {
  struct rte_mempool* pool = ut_sr_leg_pool(ctx->session.ipmx_sr, s_port);
  struct rte_mbuf* m;

  while (ctx->held_num < UT_SR_HELD_MAX && (m = rte_pktmbuf_alloc(pool)))
    ctx->held[ctx->held_num++] = m;
}

void ut_sr_set_hold(ut_sr_ctx* ctx, bool hold) {
  ctx->hold = hold;
}

void ut_sr_flush(ut_sr_ctx* ctx) {
  for (int i = 0; i < ctx->held_num; i++) rte_pktmbuf_free(ctx->held[i]);
  ctx->held_num = 0;
}

int ut_sr_wire_count(const ut_sr_ctx* ctx) {
  return RTE_MIN(ctx->wire_num, UT_SR_WIRE_MAX);
}

struct ut_sr_wire ut_sr_wire_at(const ut_sr_ctx* ctx, int i) {
  return ctx->wire[i];
}

uint16_t ut_sr_last_sr(const ut_sr_ctx* ctx, uint8_t pkt[UT_SR_PKT_MAX]) {
  memcpy(pkt, ctx->last_sr, ctx->last_sr_len);
  return ctx->last_sr_len;
}

uint16_t ut_sr_last_sr_port(const ut_sr_ctx* ctx, int s_port,
                            uint8_t pkt[UT_SR_PKT_MAX]) {
  memcpy(pkt, ctx->last_port_sr[s_port], ctx->last_port_sr_len[s_port]);
  return ctx->last_port_sr_len[s_port];
}

void ut_sr_counts(const ut_sr_ctx* ctx, int s_port, struct ut_sr_counts* counts) {
  const struct ipmx_sr_stat* stat = ut_sr_leg_stat(ctx->session.ipmx_sr, s_port);

  counts->sent = stat->sent;
  counts->late = stat->late;
  counts->alloc_fail = stat->alloc_fail;
  counts->burst_fail = stat->burst_fail;
  counts->dropped = stat->dropped;
}

unsigned int ut_sr_pool_n(ut_sr_ctx* ctx) {
  return ipmx_sr_pool_n(&ctx->impl, &ctx->session, MTL_SESSION_PORT_P);
}

unsigned int ut_sr_pool_in_use(const ut_sr_ctx* ctx, int s_port) {
  return rte_mempool_in_use_count(ut_sr_leg_pool(ctx->session.ipmx_sr, s_port));
}

const char* ut_sr_pool_name(const ut_sr_ctx* ctx, int s_port) {
  return ctx->pool_name[s_port];
}

uint64_t ut_sr_rl_lead_ns(ut_sr_ctx* ctx, int s_port, uint64_t pad_ns,
                          uint32_t pad_size) {
  struct st_tx_video_rl_plan plan;

  memset(&plan, 0, sizeof(plan));
  plan.pad_ns = pad_ns;
  plan.pad_size = pad_size;
  return ipmx_sr_tx_rl_lead_ns(&ctx->session, s_port, &plan);
}

void ut_sr_trs_setup(ut_sr_ctx* ctx, unsigned int bulk, long double trs_ns,
                     uint32_t warm_pkts) {
  ctx->session.bulk = bulk;
  ctx->session.pacing.trs = trs_ns;
  ctx->session.pacing.warm_pkts = warm_pkts;
  st_tx_video_pacing_sync(&ctx->session.pacing);
  ctx->session.st20_pkt_info[ST20_PKT_TYPE_NORMAL].size = UT_SR_PAD_SIZE;
}

void ut_sr_set_now(ut_sr_ctx* ctx, uint64_t now_ns) {
  ctx->now = now_ns;
}

int ut_sr_trs_arm(ut_sr_ctx* ctx, long double pad_ns, long double credit_ns) {
  struct st_tx_video_session_impl* s = &ctx->session;
  struct st_tx_video_rl_plan* plan = &s->rl_plan[MTL_SESSION_PORT_P];
  struct rte_mbuf** trim_pad = s->trim_pad[MTL_SESSION_PORT_P];

  trim_pad[ST_TX_VIDEO_RL_TRIM_PAD_COARSE] =
      ut_sr_pad(UT_SR_PAD_SIZE - ST_TX_VIDEO_RL_TRIM_COARSE);
  trim_pad[ST_TX_VIDEO_RL_TRIM_PAD_FINE] =
      ut_sr_pad(UT_SR_PAD_SIZE - ST_TX_VIDEO_RL_TRIM_FINE);
  s->pre_arm_pad[MTL_SESSION_PORT_P] = ut_sr_pad(UT_SR_PAD_SIZE);
  if (!trim_pad[ST_TX_VIDEO_RL_TRIM_PAD_COARSE] ||
      !trim_pad[ST_TX_VIDEO_RL_TRIM_PAD_FINE] || !s->pre_arm_pad[MTL_SESSION_PORT_P])
    return -ENOMEM;
  plan->pad_ns = pad_ns;
  plan->bucket_ns = credit_ns;
  plan->pad_size = UT_SR_PAD_SIZE;
  plan->trim_pads = st_tx_video_rl_trim_pads(UT_SR_PAD_SIZE);
  /* as tv_rl_plan_init() sizes the anchor of a plan */
  plan->anchor_pads =
      RTE_MIN(ceill((plan->bucket_ns + ST_TX_VIDEO_RL_TICK_NS + ST_TX_VIDEO_RL_STALL_NS) /
                    pad_ns),
              ST_TX_VIDEO_RL_MAX_PADS_PER_BURST);
  plan->armed = true;
  return 0;
}

void ut_sr_trs_set_absorb(ut_sr_ctx* ctx, long double absorb_ns) {
  ctx->session.rl_plan[MTL_SESSION_PORT_P].absorb_ns = absorb_ns;
}

long double ut_sr_trs_pads_end(const ut_sr_ctx* ctx, int s_port) {
  return ctx->session.trs_rl_pads_end[s_port];
}

int ut_sr_trs_enqueue(ut_sr_ctx* ctx, uint32_t pkt_idx, uint32_t rtp_ts,
                      uint64_t target) {
  void* m = ut_sr_pkt(ctx, MTL_SESSION_PORT_P, pkt_idx, rtp_ts, target);
  if (!m) return -ENOMEM;
  if (rte_ring_sp_enqueue(ctx->session.ring[MTL_SESSION_PORT_P], m) < 0) {
    rte_pktmbuf_free(m);
    return -ENOSPC;
  }
  return 0;
}

static int ut_sr_call(ut_sr_ctx* ctx, int (*tasklet)(struct mtl_main_impl*,
                                                     struct st_tx_video_session_impl*,
                                                     enum mtl_session_port)) {
  ut_sr_active_ctx = ctx;
  int ret = tasklet(&ctx->impl, &ctx->session, MTL_SESSION_PORT_P);
  ut_sr_active_ctx = NULL;
  return ret;
}

int ut_sr_call_rl(ut_sr_ctx* ctx) {
  return ut_sr_call(ctx, video_trs_rl_burst);
}

int ut_sr_call_tsc(ut_sr_ctx* ctx) {
  return ut_sr_call(ctx, video_trs_tsc_burst);
}

int ut_sr_call_be(ut_sr_ctx* ctx) {
  return ut_sr_call(ctx, video_trs_be_burst);
}

void ut_sr_recover(ut_sr_ctx* ctx) {
  ut_ring_drain(ctx->session.ring[MTL_SESSION_PORT_P]);
  st_tx_video_transmitter_state_cleanup(&ctx->session);
}

void ut_sr_set_link_down(ut_sr_ctx* ctx, bool down) {
  rte_atomic32_set(&ctx->impl.inf[MTL_PORT_P].link_down, down);
}

int ut_sr_call_ptp(ut_sr_ctx* ctx) {
  return ut_sr_call(ctx, video_trs_ptp_burst);
}

int ut_sr_set_launch_time(ut_sr_ctx* ctx, int s_port) {
  static const struct rte_mbuf_dynfield desc = {
      .name = "ut_sr_launch_time",
      .size = sizeof(uint64_t),
      .align = __alignof__(uint64_t),
  };
  static const struct rte_mbuf_dynflag flag = {.name = "ut_sr_launch_time_flag"};
  struct mt_interface* inf = mt_if(&ctx->impl, ctx->session.port_maps[s_port]);
  int offset = rte_mbuf_dynfield_register(&desc);
  int bit = rte_mbuf_dynflag_register(&flag);

  if (offset < 0 || bit < 0) return -EIO;
  inf->tx_dynfield_offset = offset;
  inf->tx_launch_time_flag = RTE_BIT64(bit);
  return 0;
}

int ut_sr_call_launch_time(ut_sr_ctx* ctx) {
  int ret = ut_sr_set_launch_time(ctx, MTL_SESSION_PORT_P);
  if (ret) return ret;
  return ut_sr_call(ctx, video_trs_tsn_burst);
}
