/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2022 Intel Corporation
 */

#ifndef _MT_LIB_ST_HEAD_H_
#define _MT_LIB_ST_HEAD_H_

#include "../mt_header.h"
#include "st20_api.h"
#include "st30_api.h"
#include "st40_api.h"
#include "st_convert.h"
#include "st_fmt.h"
#include "st_pipeline_api.h"
#include "st_pkt.h"
#include "st_tx_video_rl.h"

#define ST_MAX_NAME_LEN (32)

/* max 12 1080p tx session per sch lcore */
#define ST_QUOTA_TX1080P_PER_SCH (12)
/* max 8 1080p rtp tx session per sch lcore */
#define ST_QUOTA_TX1080P_RTP_PER_SCH (8)
/* max 12 1080p rx session per sch lcore */
#define ST_QUOTA_RX1080P_PER_SCH (12)
/* max 12 1080p rtp rx session per sch lcore, rtp unpack run on other threads */
#define ST_QUOTA_RX1080P_RTP_PER_SCH (12)
/* max 8 1080p rx(without DMA) session per sch lcore */
#define ST_QUOTA_RX1080P_NO_DMA_PER_SCH (8)
/* max 11 1080p rx(without DMA) frame session per sch lcore on a dense rx ring */
#define ST_QUOTA_RX1080P_NO_DMA_FRAME_PER_SCH (11)
/* the rx ring depths of the 11 a sch packing */
#define ST_QUOTA_RX1080P_NO_DMA_FRAME_DESC_MIN (512)
#define ST_QUOTA_RX1080P_NO_DMA_FRAME_DESC_MAX (1024)

#define ST_SCH_MAX_TX_VIDEO_SESSIONS (60) /* max video tx sessions per sch lcore */
#define ST_SCH_MAX_RX_VIDEO_SESSIONS (60) /* max video rx sessions per sch lcore */
#define ST_SESSION_MAX_BULK (4)
/* the bulk of an all-RL ST20 frame-level TX session with the Sapphire Rapids tuning, on
 * Sapphire Rapids and later Xeons by default */
#define ST_TX_VIDEO_RL_BULK (16)
/* the largest bulk, a multiple of ST_SESSION_MAX_BULK (tv_bulk() checks both) */
#define ST_TX_VIDEO_MAX_BULK (16)
#define ST_TX_VIDEO_SESSIONS_RING_SIZE (512)
/* old pools a TX recovery could not free yet: 4 recoveries of a redundant session */
#define ST_TX_VIDEO_PARKED_MEMPOOLS (16)

/* number of tmstamp it will tracked for out of order pkts */
#define ST_VIDEO_RX_REC_NUM_OFO (2)
/* an RX video frame session above this rate gets a pkt lcore, unless it has a DMA dev */
#define ST_RX_VIDEO_PKT_LCORE_MBPS ((uint64_t)40 * 1000)
/* number of slices it will tracked as out of order pkts */
#define ST_VIDEO_RX_SLICE_NUM (32)
/* sync to atomic if reach this threshold */
#define ST_VIDEO_STAT_UPDATE_INTERVAL (1000)
/* data size for each pkt in block packing mode */
#define ST_VIDEO_BPM_SIZE (1260)

/* max tx/rx audio(st30) sessions */
#define ST_SCH_MAX_TX_AUDIO_SESSIONS (512) /* max audio tx sessions per sch lcore */
#define ST_TX_AUDIO_SESSIONS_RING_SIZE (ST_SCH_MAX_TX_AUDIO_SESSIONS * 2)
#define ST_SCH_MAX_RX_AUDIO_SESSIONS (512 * 2) /* max audio rx sessions per sch lcore */

/* max tx/rx anc(st40) sessions */
#define ST_MAX_TX_ANC_SESSIONS (180)
#define ST_TX_ANC_SESSIONS_RING_SIZE (512)
#define ST_MAX_RX_ANC_SESSIONS (180)

/* max dl plugin lib number */
#define ST_MAX_DL_PLUGINS (8)
/* max encoder devices number */
#define ST_MAX_ENCODER_DEV (8)
/* max decoder devices number */
#define ST_MAX_DECODER_DEV (8)
/* max converter devices number */
#define ST_MAX_CONVERTER_DEV (8)
/* max sessions number per encoder */
#define ST_MAX_SESSIONS_PER_ENCODER (16)
/* max sessions number per decoder */
#define ST_MAX_SESSIONS_PER_DECODER (16)
/* max sessions number per converter */
#define ST_MAX_SESSIONS_PER_CONVERTER (16)

#define ST_TX_DUMMY_PKT_IDX (0xFFFFFFFF)

#define ST_SESSION_STAT_TIMEOUT_US (10)

#define ST_SESSION_REDUNDANT_ERROR_THRESHOLD (20)

/* udp port of the session 0 of a manager if the app gives none, two more for each next */
#define ST20_DEFAULT_UDP_PORT (10000)
#define ST30_TX_DEFAULT_UDP_PORT (10100)
#define ST40_TX_DEFAULT_UDP_PORT (10200)
#define ST30_RX_DEFAULT_UDP_PORT (20000)
#define ST40_RX_DEFAULT_UDP_PORT (30000)

enum st21_tx_frame_status {
  ST21_TX_STAT_UNKNOWN = 0,
  ST21_TX_STAT_WAIT_FRAME,
  ST21_TX_STAT_SENDING_PKTS,
  ST21_TX_STAT_WAIT_PKTS,
};

enum st30_tx_frame_status {
  ST30_TX_STAT_UNKNOWN = 0,
  ST30_TX_STAT_WAIT_FRAME,
  ST30_TX_STAT_SENDING_PKTS,
};

enum st40_tx_frame_status {
  ST40_TX_STAT_UNKNOWN = 0,
  ST40_TX_STAT_WAIT_FRAME,
  ST40_TX_STAT_SENDING_PKTS,
};

struct st_tx_muf_priv_data {
  uint64_t tsc_time_stamp; /* tsc pacing target; all-RL st20 frames: pkt 0 only */
  uint64_t ptp_time_stamp; /* ptp pacing target; all-RL st20 frames: pkt 0 only */
  void* priv;              /* private data to current frame */
  uint32_t idx;            /* index of packet in current frame */
  int32_t vrx_room_ns;     /* st20: pacing.vrx_room_ns of its frame */
};

struct st_rx_muf_priv_data {
  uint32_t offset;
  uint32_t len;
  uint32_t lender;
  uint32_t padding;
};

/* the frame is malloc by rte malloc, not ext or head split */
#define ST_FT_FLAG_RTE_MALLOC (MTL_BIT32(0))
/* ext frame by application */
#define ST_FT_FLAG_EXT (MTL_BIT32(1))
/* the frame is malloc by gpu zero-level api */
#define ST_FT_FLAG_GPU_MALLOC (MTL_BIT32(2))

/* IOVA mapping info of each page in frame, used for IOVA:PA mode */
struct st_page_info {
  rte_iova_t iova; /* page begin iova */
  void* addr;      /* page begin va */
  size_t len;      /* page length */
};

/* sh_info of a frame: the session survives ST_FT_SH_INFO_MAX - 1 dead TX queues */
#define ST_FT_SH_INFO_MAX (4)

/* describe the frame used in transport(both tx and rx) */
struct st_frame_trans {
  int idx;
  void* addr;                      /* virtual address */
  rte_iova_t iova;                 /* iova for hw */
  struct st_page_info* page_table; /* page table for hw, used for IOVA:PA mode */
  uint16_t page_table_len;         /* page table len for hw, used for IOVA:PA mode */
  rte_atomic32_t refcnt;           /* 0 means it's free */
  void* priv;                      /* private data for lib */

  uint32_t flags; /* ST_FT_FLAG_* */
  /* st20 tx zero copy: the chain mbufs of the frame count on sh_cur, one of sh_info; the
   * others count those of dead TX queues, which keep them until the port stops */
  struct rte_mbuf_ext_shared_info sh_info[ST_FT_SH_INFO_MAX];
  struct rte_mbuf_ext_shared_info* sh_cur;
  /* direct chain, per sh_info slot, a bit per session port: a count while a NIC ring
   * that lost its link may hold pkts of the frame that hold no count */
  uint8_t sh_pins[ST_FT_SH_INFO_MAX];
  uint8_t link_stale_sh; /* sh_info bits retired for a redundant link down */
  uint8_t tx_unsent;     /* tx: a bit per leg that did not send the whole frame */
  bool link_held;        /* held at a link resync, see tv_link_drain() */
  void* done_addr;       /* st20 tx ext: the cleared addr, during notify_frame_done */

  void* user_meta; /* the meta data from user */
  size_t user_meta_buffer_size;
  size_t user_meta_data_size;

  /* metadata */
  union {
    struct st20_tx_frame_meta tv_meta;
    struct st22_tx_frame_meta tx_st22_meta;
    struct st20_rx_frame_meta rv_meta; /* not use now */
    struct st30_tx_frame_meta ta_meta;
    struct st30_rx_frame_meta ra_meta; /* not use now */
    struct st40_tx_frame_meta tc_meta;
  };
  union { /* st20/st22 tx: the meta notify_frame_done reports, kept past the release */
    struct st20_tx_frame_meta done_tv_meta;
    struct st22_tx_frame_meta done_st22_meta;
  };
};

/* timing for pacing */
struct st_tx_video_pacing {
  long double trs;        /* in ns for of 2 consecutive packets, T-Frame / N-Packets */
  long double tr_offset;  /* in ns, tr offset time of each frame */
  uint32_t vrx;           /* packets unit, VRX start value of each frame */
  uint32_t warm_pkts;     /* packets unit, pkts for RL pacing warm boot */
  uint32_t warmup_u32;    /* warm_pkts * trs in ns, UINT32_MAX: recompute */
  uint32_t near_lead_u32; /* 2 * warm_pkts * trs in ns, UINT32_MAX: recompute */
  long double frame_time; /* time of the frame in nanoseconds */
  long double frame_time_sampling; /* time of the frame in sampling(90k) */
  /* in ns, idle time at the end of frame, frame_time - tr_offset - (trs * pkts) */
  long double frame_idle_time;
  long double reactive;
  float pad_interval; /* padding pkt interval(pkts level) for RL pacing */
  /* in ns, the worst snap, tv_snap_loss_ns() truncated for the per-frame room */
  int32_t snap_loss_ns;
  /* in ns, how much less than snap_loss_ns the current frame's snap took */
  int32_t vrx_room_ns;
  uint32_t bulk4_trs_u32; /* ST_SESSION_MAX_BULK * trs in ns, UINT32_MAX: recompute */

  uint64_t cur_epochs; /* epoch of current frame */
  bool epoch_resync;   /* cur_epochs is stale, see tv_prev_epoch() */
  /* timestamp for rtp header */
  uint32_t rtp_time_stamp;
  /* from the time of the frame to that of its rtp_time_stamp, may wrap */
  uint64_t rtp_delta_ns;
  long double tsc_time_cursor; /* in ns, tsc time cursor for packet pacing */
  long double ptp_time_cursor; /* in ns, ptp time cursor for packet pacing */
  /* ptp time may onward */
  uint32_t max_onward_epochs;
  uint64_t tsc_time_frame_start; /* start tsc time for frame start */
  /* in ns, start of the last frame if it was EXACT-paced with a TAI, else 0: the next
   * default-paced frame keeps one frame time after it, so the two do not overlap */
  uint64_t exact_start_tai;
  /* in ns, start of the last user-paced frame (exact or not); cleared by the first
   * default-paced frame built after PTP time reaches it. While it is ahead, the
   * onward-range resync must not schedule later frames before it, as the FIFO ring
   * sends them after it anyway */
  uint64_t user_start_tai;
};

static inline void st_tx_video_pacing_sync(struct st_tx_video_pacing* p) {
  uint64_t warm_ns = (uint64_t)(p->warm_pkts * p->trs);
  uint64_t near_ns = (uint64_t)(2 * p->warm_pkts * p->trs);
  uint64_t bulk4_ns = (uint64_t)(ST_SESSION_MAX_BULK * p->trs);
  p->warmup_u32 = warm_ns < UINT32_MAX ? (uint32_t)warm_ns : UINT32_MAX;
  p->near_lead_u32 = near_ns < UINT32_MAX ? (uint32_t)near_ns : UINT32_MAX;
  p->bulk4_trs_u32 = bulk4_ns < UINT32_MAX ? (uint32_t)bulk4_ns : UINT32_MAX;
}

static inline uint64_t st_tx_video_pacing_warmup_ns(const struct st_tx_video_pacing* p) {
  if (likely(p->warmup_u32 != UINT32_MAX)) return p->warmup_u32;
  return (uint64_t)(p->warm_pkts * p->trs);
}

static inline uint64_t st_tx_video_pacing_near_lead_ns(
    const struct st_tx_video_pacing* p) {
  if (likely(p->near_lead_u32 != UINT32_MAX)) return p->near_lead_u32;
  return (uint64_t)(2 * p->warm_pkts * p->trs);
}

/* tx * trs; whole bulk-4 slices add their cached trs, as that many bulk-4 bursts do */
static inline uint64_t st_tx_video_pacing_tx_trs(const struct st_tx_video_pacing* p,
                                                 uint16_t tx) {
  if (likely(!(tx % ST_SESSION_MAX_BULK) && p->bulk4_trs_u32 != UINT32_MAX))
    return (uint64_t)(tx / ST_SESSION_MAX_BULK) * p->bulk4_trs_u32;
  return (uint64_t)(tx * p->trs);
}

enum st_tx_video_rl_state {
  ST_TX_VIDEO_RL_STATE_IDLE = 0,
  ST_TX_VIDEO_RL_STATE_WAIT_WARMUP,
  ST_TX_VIDEO_RL_STATE_WAIT_TARGET,
};

enum st20_packet_type {
  ST20_PKT_TYPE_NORMAL = 0,
  ST20_PKT_TYPE_EXTRA,
  ST20_PKT_TYPE_FRAME_TAIL,
  ST20_PKT_TYPE_LINE_TAIL,
  ST20_PKT_TYPE_MAX,
};

/* info of each type of packets */
struct st20_packet_group_info {
  uint32_t size;   /* size of packet including header for this type */
  uint32_t number; /* number of packets in frame for this type */
};

/* len: 22(0x16) */
struct st22_jpvi {
  uint32_t lbox; /* box length */
  char tbox[4];  /* box type */
  uint32_t brat;
  uint32_t frat;
  uint16_t schar;
  uint32_t tcod;
} __attribute__((__packed__));

/* len: 12(0x0C) */
struct st22_jxpl {
  uint32_t lbox; /* box lenght */
  char tbox[4];  /* box type */
  uint16_t ppih;
  uint16_t plev;
} __attribute__((__packed__));

/* len: 42(0x2A) */
struct st22_jpvs {
  uint32_t lbox; /* box lenght */
  char tbox[4];  /* box type */
  struct st22_jpvi jpvi;
  struct st22_jxpl jxpl;
} __attribute__((__packed__));

/* len: 18(0x12) */
struct st22_colr {
  uint32_t lbox; /* box lenght */
  char tbox[4];  /* box type */
  uint8_t meth;
  uint8_t prec;
  uint8_t approx;
  uint8_t methdat[7];
} __attribute__((__packed__));

/* len: 60(0x3C) */
struct st22_boxes {
  struct st22_jpvs jpvs;
  struct st22_colr colr;
} __attribute__((__packed__));

struct st22_tx_video_info {
  /* app callback */
  int (*get_next_frame)(void* priv, uint16_t* next_frame_idx,
                        struct st22_tx_frame_meta* meta);
  int (*notify_frame_done)(void* priv, uint16_t frame_idx,
                           struct st22_tx_frame_meta* meta);

  struct st22_rfc9134_rtp_hdr rtp_hdr[MTL_SESSION_PORT_MAX];
  int pkt_idx;           /* for P&F counter*/
  size_t cur_frame_size; /* size per frame */
  int frame_idx;         /* The Frame (F) counter */

  struct st22_boxes st22_boxes;
  int st22_total_pkts;
};

struct st_vsync_info {
  struct st10_vsync_meta meta;
  uint64_t next_epoch_tsc;
  bool init;
};

/* zero copy: the app is asked for a frame once the earlier ones are reclaimed */
struct st_tx_video_reclaim {
  bool enabled;
  uint64_t last_tsc;
  uint64_t wait_tsc; /* 0 while no frame is waited for */
};

/* the RL events of the tx_rl_event probe, numbered as mt_usdt_provider.d lists them */
enum st_tx_video_rl_cause {
  ST_TX_VIDEO_RL_CAUSE_VRX = 0,
  ST_TX_VIDEO_RL_CAUSE_START_LATE = 1,
};

/* Per session, summed over its ports since the last stats dump */
struct st_tx_video_rl_stat {
  /* frames a pkt of which may have reached the receiver past its drain slot */
  uint64_t vrx_frames;
  uint64_t vrx_pkt0;        /* of them, those flagged at packet 0 */
  uint64_t vrx_late_max_ns; /* such a pkt, the latest past its own target */
  uint64_t start_late;      /* frames started past their target by over the budget */
  uint64_t start_late_max_ns;
  /* frames whose pre-arm found the frame before still queued, counted per leg as
   * vrx_frames is: a 2022-7 frame behind on both legs counts twice */
  uint64_t pre_arm_behind;
  uint64_t pads_left_out; /* in-frame pads left out behind a held queue end */
};

/* The RL queue end of a port: a lower bound of when the NIC ends what is queued, held
 * from a refused burst of video pkts until the shaper may have run dry, 0 while none is
 * held; see video_trs_rl_queue_full(). */
struct st_tx_video_rl_queue {
  uint64_t end_tsc;
  uint32_t ring_ns; /* a full ring's shaper time, at least; 0: the port never holds one */
  uint32_t byte_q16; /* a byte's shaper time in ns << 16, rounded down */
};

/* a TX queue that refuses each burst for so long is hung */
#define ST_TX_HANG_DETECT_NS ((uint64_t)NS_PER_S)

/* the TX view of a port link flag; tsc: the time of the last change */
struct st_tx_link {
  bool down;
  uint64_t tsc;
  /* audio and ancillary, see st_tx_link_burst(); video: hung, on a kernel port */
  uint64_t refused_tsc; /* the first refused burst since the queue took a pkt, 0: none */
  bool hung;            /* refused for the hang time or for good, and no new queue came */
  bool renew;           /* an attach asks for one more try to get a new queue */
  bool lasts;           /* hung for more than one pkt */
  bool told;            /* of this hang, at told_tsc */
  uint64_t told_tsc;
  uint32_t hang_id;  /* counts the hangs: each session is told once of each */
  uint32_t unproven; /* pkts a new queue must take yet to show that it completes some */
  int stat_drop;     /* the pkts dropped with no link or queue */
};

struct st_tx_video_session_impl {
  struct mtl_main_impl* impl;
  struct st_tx_video_sessions_mgr* mgr;
  int socket_id;
  bool active;
  enum mtl_port port_maps[MTL_SESSION_PORT_MAX];
  struct rte_mempool* mbuf_mempool_hdr[MTL_SESSION_PORT_MAX];
  bool mbuf_mempool_reuse_rx[MTL_SESSION_PORT_MAX]; /* af_xdp zero copy */
  struct rte_mempool* mbuf_mempool_chain;
  struct rte_mempool* mbuf_mempool_copy_chain;
  struct rte_mempool* mbuf_mempool_parked[ST_TX_VIDEO_PARKED_MEMPOOLS];
  uint64_t mbuf_mempool_parked_tsc[ST_TX_VIDEO_PARKED_MEMPOOLS];
  bool tx_mono_pool;   /* if reuse tx mono pool */
  bool tx_no_chain;    /* if tx not use chain mbuf */
  bool multi_src_port; /* if tx use multiple src port */
  /* only a frame's last payload mbuf holds its extbuf */
  bool tx_direct_chain;
  /* if the eth dev support chain buff */
  bool eth_has_chain[MTL_SESSION_PORT_MAX];
  /* if the eth dev support ipv4 checksum offload */
  bool eth_ipv4_cksum_offload[MTL_SESSION_PORT_MAX];
  unsigned int ring_count;
  struct rte_ring* ring[MTL_SESSION_PORT_MAX];
  struct rte_ring* packet_ring;     /* rtp ring */
  struct rte_mbuf* rtp_pending_pkt; /* first pkt of the next RTP frame after resync */
  bool rtp_drop_frame;              /* drop tail pkts of the cut RTP frame after resync */
  int user_tai_offset;              /* dynfield of st20_/st22_tx_put_mbuf_tai() tai */
  struct mt_txq_entry* queue[MTL_SESSION_PORT_MAX];
  int idx; /* index for current tx_session */
  uint64_t advice_sleep_us;
  int recovery_idx;

  struct st_tx_video_session_handle_impl* st20_handle;
  struct st22_tx_video_session_handle_impl* st22_handle;

  uint16_t st20_src_port[MTL_SESSION_PORT_MAX]; /* udp port */
  uint16_t st20_dst_port[MTL_SESSION_PORT_MAX]; /* udp port */
  struct st_rfc4175_video_hdr s_hdr[MTL_SESSION_PORT_MAX];

  struct st_tx_video_pacing pacing;
  enum st21_tx_pacing_way pacing_way[MTL_SESSION_PORT_MAX];
  /* the pacing a port's visit runs, set by st_video_trs_select_pacing_burst() */
  int (*pacing_burst[MTL_SESSION_PORT_MAX])(struct mtl_main_impl* impl,
                                            struct st_tx_video_session_impl* s,
                                            enum mtl_session_port s_port);

  struct st_vsync_info vsync;
  bool second_field;
  int usdt_frame_cnt;

  struct st20_tx_ops ops;
  char ops_name[ST_MAX_NAME_LEN];
  enum mt_handle_type s_type; /* st22 or st20 */

  unsigned int bulk;                      /* Enqueue bulk objects on the ring */
  int inflight_cnt[MTL_SESSION_PORT_MAX]; /* for stats */

  /* info for transmitter */
  uint64_t trs_target_tsc[MTL_SESSION_PORT_MAX];
  /* the pre-arm kept its last burst back, to send it with packet 0 */
  bool trs_rl_tail[MTL_SESSION_PORT_MAX];
  /* an RL bulk of 16: trs_inflight starts at a slice whose pad is not decided yet */
  bool trs_inflight_new_slice[MTL_SESSION_PORT_MAX];
  /* when the shaper (RL) or launch time (TSN) finishes the pkts sent so far */
  uint64_t trs_wire_tsc[MTL_SESSION_PORT_MAX];
  /* the frame of the last packet 0 the NIC took */
  struct st_frame_trans* trs_frame_started[MTL_SESSION_PORT_MAX];
  /* pkts the NIC takes after the link up before it freed all it held at the down */
  uint32_t trs_link_fence[MTL_SESSION_PORT_MAX];
  uint64_t trs_link_resume_tsc[MTL_SESSION_PORT_MAX]; /* see video_trs_link_down() */
  uint64_t trs_released[MTL_SESSION_PORT_MAX];        /* trs->visit of its last release */
  unsigned int trs_inflight_num[MTL_SESSION_PORT_MAX];
  unsigned int trs_inflight_idx[MTL_SESSION_PORT_MAX];
  unsigned int trs_pad_inflight_num[MTL_SESSION_PORT_MAX]; /* inflight padding */
  int trs_inflight_cnt[MTL_SESSION_PORT_MAX];              /* for stats */
  /* the pad the trs_pad_inflight_num refused copies retry as, each holding a reference */
  struct rte_mbuf* trs_pad_inflight[MTL_SESSION_PORT_MAX];
  unsigned int trs_inflight_num2[MTL_SESSION_PORT_MAX];
  unsigned int trs_inflight_idx2[MTL_SESSION_PORT_MAX];
  int trs_inflight_cnt2[MTL_SESSION_PORT_MAX]; /* for stats */
  enum st_tx_video_rl_state rl_state[MTL_SESSION_PORT_MAX];

  /* the last burst succ time(tsc) */
  uint64_t last_burst_succ_time_tsc[MTL_SESSION_PORT_MAX];
  bool tx_queue_recovery_pending[MTL_SESSION_PORT_MAX];
  struct st_tx_link tx_link[MTL_SESSION_PORT_MAX];
  uint8_t tx_link_resync; /* a bit per leg that found its link down */
  bool tx_link_drain;     /* frames held over a link resync, see tv_link_drain() */
  uint64_t tx_link_drain_tsc;
  uint64_t tx_link_up_tsc; /* the last tv_link_drain() with a leg down */
  uint8_t tx_link_stale;   /* a bit per leg that lost its link at the resync */
  uint8_t tx_link_live;    /* a bit per leg whose NIC freed pkts since the resync */
  uint8_t tx_link_short;   /* a bit per stale leg short of an rs batch at the resync */
  /* when up legs drained pre-resync rings, 0: none */
  uint64_t tx_link_release_tsc;
  struct rte_mempool* tx_link_stale_pool[MTL_SESSION_PORT_MAX];
  uint64_t tx_hang_detect_time_thresh;
  /* the pkts the builder and the transmitter hold, behind the scalars of their visits */
  struct rte_mbuf* inflight[MTL_SESSION_PORT_MAX][ST_TX_VIDEO_MAX_BULK];
  struct rte_mbuf* trs_inflight[MTL_SESSION_PORT_MAX][ST_TX_VIDEO_MAX_BULK];
  struct rte_mbuf* trs_inflight2[MTL_SESSION_PORT_MAX][ST_TX_VIDEO_MAX_BULK];

  /* frame info */
  size_t st20_frame_size;   /* size per frame */
  size_t st20_fb_size;      /* frame buffer size, with lines' padding */
  size_t st20_linesize;     /* line size including padding bytes */
  uint16_t st20_frames_cnt; /* numbers of frames requested */
  struct st_frame_trans* st20_frames;

  uint16_t st20_frame_idx; /* current frame index */
  enum st21_tx_frame_status st20_frame_stat;
  struct st_tx_video_reclaim reclaim;
  uint16_t st20_frame_lines_ready;
  bool st20_frame_lines_waited; /* this frame waited for the app's lines */
  bool stamp_all; /* the builder stamps every pkt, set by tv_init_stamp_all() */

  struct st20_pgroup st20_pg;
  struct st_fps_timing fps_tm;
  int st20_bytes_in_line;    /* number of bytes per each line, 4800 for 1080p */
  int st20_pkts_in_line;     /* number of packets per each line, 4 for 1080p */
  uint16_t st20_pkt_len;     /* data len(byte) for each pkt, 1200 */
  uint16_t st20_pkt_size;    /* size for each rtp which include all hdr */
  uint16_t rtp_pkt_max_size; /* max size for user rtp pkt */
  int st20_total_pkts;       /* total pkts in one frame, ex: 4320 for 1080p */
  int st20_pkt_idx;          /* pkt index in current frame, start from zero */
  uint32_t st20_seq_id;      /* seq id for each pkt */
  uint32_t st20_rtp_time;    /* keep track of rtp time */
  int st21_vrx_narrow;       /* pass criteria for narrow */
  int st21_vrx_wide;         /* pass criteria for wide */

  struct st20_packet_group_info st20_pkt_info[ST20_PKT_TYPE_MAX];
  struct rte_mbuf* pad[MTL_SESSION_PORT_MAX][ST20_PKT_TYPE_MAX];
  struct rte_mbuf* trim_pad[MTL_SESSION_PORT_MAX][ST_TX_VIDEO_RL_TRIM_PAD_MAX];
  /* the uncut pre-arm pad, max(NORMAL, ST_TX_VIDEO_RL_PRE_ARM_PAD) bytes, built on every
   * RL port */
  struct rte_mbuf* pre_arm_pad[MTL_SESSION_PORT_MAX];

  /* the cpu resource to handle tx, 0: full, 100: cpu is very busy */
  double cpu_busy_score;
  rte_atomic32_t cbs_build_timeout;

  /* info for st22 */
  struct st22_tx_video_info* st22_info;
  uint16_t st22_box_hdr_length;
  size_t st22_codestream_size;

  struct mt_rtcp_tx* rtcp_tx[MTL_SESSION_PORT_MAX];
  struct mt_rxq_entry* rtcp_q[MTL_SESSION_PORT_MAX];

  /* API counters, loaded lock-free by stats get, a formal C11 race that aligned 64-bit
   * counters on 64-bit targets survive: after tv_attach() only ++ / += by the session's
   * scheduler thread, no memset, struct assign or constant stores */
  struct st20_tx_user_stats port_user_stats;
  struct st20_tx_user_stats stat_snapshot; /* for delta computation in stat dump */
  struct st_tx_video_rl_stat stat_rl;      /* since the last stats dump */
  /* internal-only stats (not in public API, reset per period) */
  int stat_pkts_burst;
  int stat_pkts_burst_dummy;
  int stat_pkts_link_down_drop;
  int stat_trs_ret_code[MTL_SESSION_PORT_MAX];
  int stat_build_ret_code;
  uint64_t stat_last_time;
  bool stat_user_busy_first;
  uint32_t stat_max_next_frame_us;
  uint32_t stat_max_notify_frame_us;
  double stat_cpu_busy_score;
  struct mt_stat_u64 stat_time;
  /* how far the next pkt to build is ahead of the wire at a builder visit: the shortest
   * since the stats took it, INT64_MAX for none */
  int64_t lead_min_ns;
  /* Stats API state: only st20_tx_get_session_stats() and st20_tx_reset_session_stats()
   * use it, the tasklets never do. A reset copies port_user_stats into stat_api_base
   * under stat_reset_lock; a get takes no lock and returns port_user_stats minus
   * stat_api_base. The lock only keeps two resets apart, on whichever thread calls
   * reset: an app thread, or a session callback on the scheduler's thread. */
  rte_spinlock_t stat_reset_lock;
  struct st20_tx_user_stats stat_api_base;
  /* the burst a session visit runs, set at attach by tv_select_build_burst() */
  int (*build_burst)(struct mtl_main_impl* impl, struct st_tx_video_session_impl* s);

  /* cold, read once a frame, so it sits last, off the hot cache lines */
  struct st_tx_video_rl_plan rl_plan[MTL_SESSION_PORT_MAX];
  /* RL transmitter state of packet 0 and the reclaim */
  /* when the oldest TX batch no tx_burst has gone for is done; every RL burst reads it,
   * a refused or short one raises it */
  uint64_t trs_reclaim_tsc[MTL_SESSION_PORT_MAX];
  /* its batch time and ring span, set at the first due batch after a port reset */
  uint64_t trs_reclaim_batch_ns[MTL_SESSION_PORT_MAX];
  uint64_t trs_reclaim_ring_ns[MTL_SESSION_PORT_MAX];
  long double trs_rl_drained[MTL_SESSION_PORT_MAX];
  /* the latest the shaper finishes the pads queued since packet 0 was dequeued */
  long double trs_rl_pads_end[MTL_SESSION_PORT_MAX];
  bool trs_vrx_late[MTL_SESSION_PORT_MAX]; /* the frame is counted in vrx_frames */
  /* packet 0's target and VRX room: an all-RL builder stamps no other pkt */
  uint64_t trs_pkt0_tsc[MTL_SESSION_PORT_MAX];
  int32_t trs_vrx_room_ns[MTL_SESSION_PORT_MAX];
  /* on the cache line of trs_pkt0_tsc, which video_trs_rl_behind() reads with it */
  struct st_tx_video_rl_queue trs_rl_queue[MTL_SESSION_PORT_MAX];
  /* on the next line, read only on a refused burst and on a due pad behind a held end:
   * the stall a refused call may take, and trs in ns << 16, rounded up */
  uint32_t trs_rl_stall_ns[MTL_SESSION_PORT_MAX];
  uint64_t trs_rl_trs_q16;
  /* packet 0's target of the last frame counted in pre_arm_behind */
  uint64_t trs_rl_behind_tsc[MTL_SESSION_PORT_MAX];

  bool tx_frames_held;       /* mbufs in a shared TX queue still count on the frames */
  uint64_t free_deadline_ns; /* see st_tx_drain.h */
};

struct st_tx_video_sessions_mgr {
  struct mtl_main_impl* parent;
  int idx;     /* index for current session mgr */
  int max_idx; /* max session index */
  struct mt_sch_tasklet_impl* tasklet;
  uint64_t visit_tsc; /* the tsc at the start of the current transmitter call */
  /* the RL ports of each slot's session refused at its last transmitter run, as bits;
   * cleared as it is freed, moved with it on a migrate */
  _Atomic uint8_t trs_refused[ST_SCH_MAX_TX_VIDEO_SESSIONS];

  struct st_tx_video_session_impl* sessions[ST_SCH_MAX_TX_VIDEO_SESSIONS];
  /* control plane only, the tasklets skip a session while it is held */
  rte_spinlock_t mutex[ST_SCH_MAX_TX_VIDEO_SESSIONS];
  struct mt_sch_dp_slot dp_slot; /* the session the tasklets are on */
  /* the tsc at the start of the current builder call; kept last: ahead of sessions[],
   * mutex[] or dp_slot it shifts them, which slows the TX loop */
  uint64_t build_tsc;
};

struct st_video_transmitter_impl {
  struct mtl_main_impl* parent;
  struct st_tx_video_sessions_mgr* mgr;
  struct mt_sch_tasklet_impl* tasklet;
  int idx; /* index for current transmitter */
  /* the earliest RL packet 0 target held, 0 if none */
  uint64_t pkt0_tsc;
  /* the earliest target behind the refused port of session refused_sidx, scanned again
   * after that session's visit */
  uint64_t blocked_tsc;
  int refused_sidx;
  /* the targets of pkt0_tsc a scan found a session locked under, for the next call */
  uint64_t locked_tsc;
  uint64_t visit; /* the video_trs_tasklet_handler() calls so far */
};

struct st_rx_video_slot_slice {
  uint32_t offset;
  uint32_t size;
};

struct st_rx_video_slot_slice_info {
  struct st_rx_video_slot_slice slices[ST_VIDEO_RX_SLICE_NUM];
  uint32_t ready_slices;
  uint32_t extra_slices;
};

struct st_rx_video_slot_impl {
  int idx;
  int64_t tmstamp;
  uint16_t seq_id_base;     /* seq id for the first packet */
  uint32_t seq_id_base_u32; /* seq id for the first packet with u32 */
  bool seq_id_got;
  struct st_frame_trans* frame; /* only for frame type */
  uint8_t* frame_bitmap;
  size_t frame_recv_size;           /* for frame type */
  size_t pkt_lcore_frame_recv_size; /* frame_recv_size for pkt lcore */
  /* the total packets received, not include the redundant packets */
  uint32_t pkts_received;
  uint32_t pkts_recv_per_port[MTL_SESSION_PORT_MAX];
  struct st20_rx_frame_meta meta;      /* only for frame type */
  struct st22_rx_frame_meta st22_meta; /* only for st22 frame type */
  /* Second field type indicate */
  bool second_field;
  struct st_rx_video_slot_slice_info* slice_info; /* for ST20_TYPE_SLICE_LEVEL */
  /* payload len for codestream packetization mode */
  uint16_t st22_payload_length;
  uint16_t st22_box_hdr_length;
  /* timestamp(ST10_TIMESTAMP_FMT_TAI, PTP) value for the first pkt */
  uint64_t timestamp_first_pkt;
  /* Per-port high-water mark of pkt_idx within the current frame (init -1). */
  int last_pkt_idx[MTL_SESSION_PORT_MAX];
  bool pool_empty;      /* the pool had no buffer for the frame */
  bool st22_marker_got; /* the last pkt of the frame came */
  /* complete frame delivered; per-port loss accounting deferred to recycle so
   * late redundant twins are counted first */
  bool loss_pending;
};

enum st20_detect_status {
  ST20_DETECT_STAT_DISABLED = 0,
  ST20_DETECT_STAT_DETECTING,
  ST20_DETECT_STAT_SUCCESS,
  ST20_DETECT_STAT_FAIL,
};

struct st_rx_video_detector {
  enum st20_detect_status status;
  bool bpm;
  uint32_t rtp_tm[3];
  uint32_t marker_seq[3]; /* RTP seq of the last packet of each frame */
  int frame_num;
  bool single_line;
  int pkt_per_frame;

  /* detect result */
  struct st20_detect_meta meta;
};

struct st22_rx_video_info {
  /* app callback */
  int (*notify_frame_ready)(void* priv, void* frame, struct st22_rx_frame_meta* meta);

  struct st22_rx_frame_meta meta;
  size_t cur_frame_size; /* size per frame */
};

struct st_rx_video_hdr_split_info {
  void* frames;
  size_t frames_size;
  rte_iova_t frames_iova;
  uint32_t mbuf_alloc_idx;
  uint32_t mbufs_per_frame;
  uint32_t mbufs_total;
  bool mbuf_pool_ready;

  /* base frame add for current frame */
  void* cur_frame_addr;
  /* mbuf idx for current frame */
  uint32_t cur_frame_mbuf_idx;
};

struct st_rx_video_sessions_mgr; /* forward declare */

struct st_rx_session_priv {
  void* session;
  struct mtl_main_impl* impl;
  enum mtl_session_port s_port;
};

struct st_rv_tp_slot {
  /* epoch of current slot */
  uint64_t cur_epochs;

  struct st20_rx_tp_meta meta;

  uint32_t rtp_tmstamp;
  uint64_t first_pkt_time; /* ns */
  uint64_t prev_pkt_time;  /* ns */
  /* Cinst, packet level check */
  int64_t cinst_sum;
  /* vrx, packet level check */
  int64_t vrx_sum;
  /* Inter-packet time(ns), packet level check */
  int64_t ipt_sum;
};

struct st_rv_tp_stat {
  /* for the status */
  struct st_rv_tp_slot slot;
  uint32_t stat_frame_cnt;

  int32_t stat_fpt_min;
  int32_t stat_fpt_max;
  float stat_fpt_sum;
  int32_t stat_latency_min;
  int32_t stat_latency_max;
  float stat_latency_sum;
  int32_t stat_rtp_offset_min;
  int32_t stat_rtp_offset_max;
  float stat_rtp_offset_sum;
  int32_t stat_rtp_ts_delta_min;
  int32_t stat_rtp_ts_delta_max;
  float stat_rtp_ts_delta_sum;
  uint32_t stat_compliant_result[ST_RX_TP_COMPLIANT_MAX];
};

struct st_rx_video_tp {
  /* in ns for of 2 consecutive packets, T-Frame / N-Packets */
  double trs;
  /* pass criteria */
  struct st20_rx_tp_pass pass;

  /* timing info for each slot */
  struct st_rv_tp_slot slots[ST_VIDEO_RX_REC_NUM_OFO][MTL_SESSION_PORT_MAX];
  uint32_t pre_rtp_tmstamp[MTL_SESSION_PORT_MAX];
  bool pre_rtp_tmstamp_valid[MTL_SESSION_PORT_MAX]; /* 0 is a valid RTP timestamp */

  /* for the status */
  struct st_rv_tp_stat stat[MTL_SESSION_PORT_MAX];
  uint32_t stat_untrusted_pkts;
};

struct st_rx_media; /* st_media_status.h */

struct st_rx_video_session_impl {
  struct mtl_main_impl* impl;
  int idx; /* index for current session */
  int socket_id;
  bool attached;
  struct st_rx_video_sessions_mgr* parent;
  uint16_t rx_burst_size;
  uint16_t cur_succ_burst_cnt;
  bool in_continuous_burst[MTL_SESSION_PORT_MAX];

  struct st20_rx_ops ops;
  char ops_name[ST_MAX_NAME_LEN];
  uint64_t advice_sleep_us;

  enum mtl_port port_maps[MTL_SESSION_PORT_MAX];
  struct mt_rxq_entry* rxq[MTL_SESSION_PORT_MAX];

  uint16_t st20_dst_port[MTL_SESSION_PORT_MAX]; /* udp port */
  bool mcast_joined[MTL_SESSION_PORT_MAX];

  struct st_rx_video_session_handle_impl* st20_handle;
  struct st22_rx_video_session_handle_impl* st22_handle;

  struct st22_rx_video_info* st22_info;

  bool is_hdr_split;
  struct st_rx_video_hdr_split_info hdr_split_info[MTL_SESSION_PORT_MAX];

  /* st20 detector info */
  struct st_rx_video_detector detector;

  struct st_vsync_info vsync;
  int usdt_frame_cnt;

  /* frames info */
  size_t st20_frame_size;        /* size per frame, without padding */
  size_t st20_fb_size;           /* frame buffer size, with lines' padding */
  size_t st20_linesize;          /* line size including padding bytes */
  size_t st20_bytes_in_line;     /* bytes per line not including padding */
  size_t st20_frame_bitmap_size; /* bitmap size per frame */
  /* pkts of the last complete st20 frame or up to the last st22 marker, 0 until one */
  uint32_t st20_frame_pkts;
  int st20_frames_cnt; /* numbers of frames requested */
  struct st_frame_trans* st20_frames;
  struct st20_pgroup st20_pg;
  double frame_time;          /* time of the frame in nanoseconds */
  double frame_time_sampling; /* time of the frame in sampling(90k) */
  /* in ns for of 2 consecutive packets, T-Frame / N-Packets */
  double trs;

  size_t st20_uframe_size; /* size per user frame */
  struct st20_rx_uframe_pg_meta pg_meta;

  uint32_t st22_ops_flags;       /* copy of st22_rx_ops->flags */
  size_t st22_expect_frame_size; /* total frame size calculated from marker */

  /* rtp info */
  struct rte_ring* rtps_ring;

  /* Redundant packet threshold guard: Accept packets after error threshold
   * to prevent deadlock when streams reset or have large timestamp jumps.
   * Handles edge case of 2^31 timestamp wraparound (highly unlikely). */
  int redundant_error_cnt[MTL_SESSION_PORT_MAX];

  /* record two frames in case pkts out of order within marker */
  struct st_rx_video_slot_impl slots[ST_VIDEO_RX_REC_NUM_OFO];
  int slot_idx;
  int slot_max;

  /* slice info */
  uint32_t slice_lines;
  size_t slice_size;
  struct st20_rx_slice_meta slice_meta;

  /* dma dev */
  struct mtl_dma_lender_dev* dma_dev;
  uint16_t dma_nb_desc;
  struct st_rx_video_slot_impl* dma_slot;
  bool dma_copy;

  /* pcap dumper */
  struct mt_rx_pcap pcap[MTL_SESSION_PORT_MAX];

  /* additional lcore for pkt handling */
  unsigned int pkt_lcore;
  bool has_pkt_lcore;
  struct rte_ring* pkt_lcore_ring;
  rte_atomic32_t pkt_lcore_active;
  rte_atomic32_t pkt_lcore_stopped;

  /* the cpu resource to handle rx, 0: full, 100: cpu is very busy */
  double cpu_busy_score;
  double dma_busy_score;
  double imiss_busy_score;
  rte_atomic32_t dma_previous_busy_cnt;
  /* newest frame whose dma flush timed out: pkts up to it drop without another flush
   * until the session's copies drain */
  bool dma_flush_failed;
  uint32_t dma_flush_fail_tmstamp;
  rte_atomic32_t cbs_incomplete_frame_cnt;

  struct mt_rtcp_rx* rtcp_rx[MTL_SESSION_PORT_MAX];
  uint16_t burst_loss_max;
  float sim_loss_rate;
  uint16_t burst_loss_cnt;

  /* set by rv_select_handle_burst() at attach and on every detect status change */
  int (*handle_burst)(struct st_rx_video_session_impl* s, struct rte_mbuf** mbuf,
                      uint16_t nb, enum mtl_session_port s_port, bool slot_owner);

  /* if enable the parser for the st2110-21 timing */
  bool enable_timing_parser;
  bool enable_timing_parser_stat;
  bool enable_timing_parser_meta;
  struct st_rx_video_tp* tp;

  /* stat – port_user_stats is the single source for API-visible counters (monotonic) */
  struct st20_rx_user_stats port_user_stats;
  /* of port[].err_packets, for each leg: those that do not fit the ops. The others came
   * late, or found no frame. */
  uint64_t misfits[MTL_SESSION_PORT_MAX];
  uint64_t misfits_seen;     /* of the counters of the session, by its tasklet */
  struct st_rx_media* media; /* of the pipeline, for a session of mtl_session.h */
  struct st20_rx_user_stats stat_snapshot; /* for delta computation in stat dump */
  /* internal-only stats */
  rte_atomic32_t stat_frames_received; /* session-total atomic for cross-thread */
  uint64_t stat_last_time;
  uint32_t stat_max_notify_frame_us;
  double stat_cpu_busy_score;
  /* Pool-empty drops in rv_frames_get() NULL path. Snap kept alongside for
   * rv_stat delta — segregated from the wider stat_pkts_no_slot which is
   * also bumped by past-ts and DMA-busy paths. */
  uint64_t stat_pkts_pool_empty;
  uint64_t stat_pkts_pool_empty_snap;
  /* rv_dma_flush() timeouts, snap kept for the rv_stat delta */
  uint64_t stat_dma_flush_timeouts;
  uint64_t stat_dma_flush_timeouts_snap;
  /* Consecutive rv_stat intervals with back-pressure; drives the
   * "(sustained Nx)" suffix. Reset on any clean interval. */
  uint32_t stat_consecutive_busy_intervals;
  struct mt_stat_u64 stat_time;

  /* sender restart, see rv_slots_restart(); last, to keep the layout the pkts use */
  uint32_t restart_tmstamp[MTL_SESSION_PORT_MAX];   /* the port's kept far pkt */
  uint64_t restart_slot_pkts[MTL_SESSION_PORT_MAX]; /* slot pkts then, UINT64_MAX: none */
  uint32_t restart_end;   /* the newest frame before the last restart */
  int64_t restart_newest; /* the restart pkt, then newer complete frames; -1: none */
};

struct st_rx_video_sessions_mgr {
  struct mtl_main_impl* parent;
  int idx;     /* index for current session mgr */
  int max_idx; /* max session index */
  /* pkt rx task */
  struct mt_sch_tasklet_impl* pkt_rx_tasklet;

  struct st_rx_video_session_impl* sessions[ST_SCH_MAX_RX_VIDEO_SESSIONS];
  /* protect session, spin(fast) lock as it call from tasklet aslo */
  rte_spinlock_t mutex[ST_SCH_MAX_RX_VIDEO_SESSIONS];
};

struct st_tx_audio_session_pacing {
  long double trs;               /* in ns for of 2 consecutive packets */
  long double pkt_time_sampling; /* time of each pkt in sampling */
  uint64_t cur_epochs;           /* epoch of current pkt */
  /* timestamp for rtp header */
  uint32_t rtp_time_stamp;
  /* from the time of the frame to that of its rtp_time_stamp, may wrap */
  uint64_t rtp_delta_ns;
  long double ptp_time_cursor;
  /* in ns, tsc time cursor for packet pacing */
  long double tsc_time_cursor;
  /* ptp time may onward */
  uint32_t max_onward_epochs;
  /* sometimes it may reach tx_audio_session_sync_pacing in a late time */
  uint32_t max_late_epochs;
};

#define ST30_TX_RL_QUEUES_USED (2)
#define ST30_TX_RL_PADS_PER_PKT (3)

enum st30_tx_rl_stage {
  ST30_TX_RL_STAGE_PREPARE,
  ST30_TX_RL_STAGE_TRANS,
  ST30_TX_RL_STAGE_WARM_UP,
};

struct st_tx_audio_session_rl_port {
  /* two queues used per port */
  struct mt_txq_entry* queue[ST30_TX_RL_QUEUES_USED];
  struct rte_mbuf* pad; /* pkt with pad_pkt_size len */
  struct rte_mbuf* pkt; /* pkt with st30_pkt_size len */
  int cur_queue;
  int cur_pkt_idx;
  uint64_t trs_target_tsc;
  /* inflight padding */
  uint32_t trs_pad_inflight_num;
  bool force_sync_first_tsc;

  uint32_t stat_pkts_burst;
  uint32_t stat_pad_pkts_burst;
  uint32_t stat_warmup_pkts_burst;
  uint32_t stat_mismatch_sync_point;
  uint32_t stat_recalculate_warmup;
  uint32_t stat_hit_backup_cp;
};

struct st_tx_audio_session_rl_info {
  /* size for padding pkt which include the header */
  uint32_t pad_pkt_size;
  int pkts_per_sync;
  int pkts_prepare_warmup;
  uint32_t required_accuracy_ns;
  uint32_t max_warmup_trs;
  /* info per port */
  struct st_tx_audio_session_rl_port port_info[MTL_SESSION_PORT_MAX];
};

struct st_tx_audio_session_impl {
  int idx; /* index for current session */
  int socket_id;
  uint64_t free_deadline_ns; /* see st_tx_drain.h */
  struct st30_tx_ops ops;
  char ops_name[ST_MAX_NAME_LEN];
  int recovery_idx;
  bool active;
  struct st_tx_audio_sessions_mgr* mgr;

  enum mtl_port port_maps[MTL_SESSION_PORT_MAX];
  struct rte_mempool* mbuf_mempool_hdr[MTL_SESSION_PORT_MAX];
  struct rte_mempool* mbuf_mempool_chain;
  bool tx_mono_pool; /* if reuse tx mono pool */
  bool tx_no_chain;  /* if tx not use chain mbuf */
  /* if the eth dev support chain buff */
  bool eth_has_chain[MTL_SESSION_PORT_MAX];
  /* if the eth dev support ipv4 checksum offload */
  bool eth_ipv4_cksum_offload[MTL_SESSION_PORT_MAX];
  struct rte_mbuf* inflight[MTL_SESSION_PORT_MAX];
  int inflight_cnt[MTL_SESSION_PORT_MAX]; /* for stats */
  struct mt_u64_fifo* trans_ring[MTL_SESSION_PORT_MAX];
  uint16_t trans_ring_thresh;
  struct rte_mbuf* trans_ring_inflight[MTL_SESSION_PORT_MAX];
  struct rte_ring* packet_ring;
  bool pacing_in_build; /* if control pacing in the build stage */
  /* dedicated queue tx mode */
  struct mt_txq_entry* queue[MTL_SESSION_PORT_MAX];
  struct st_tx_link tx_link[MTL_SESSION_PORT_MAX]; /* of its own queues */
  uint32_t tx_hang_told[MTL_SESSION_PORT_MAX];     /* the hang_id it was told of */
  bool tx_fatal;                           /* told ST_EVENT_FATAL_ERROR, may come back */
  bool shared_queue[MTL_SESSION_PORT_MAX]; /* on the queue of the manager */

  enum st30_tx_pacing_way tx_pacing_way;
  /* for rl based pacing */
  struct st_tx_audio_session_rl_info rl;

  uint16_t st30_frames_cnt; /* numbers of frames requested */
  struct st_frame_trans* st30_frames;
  uint32_t st30_frame_size; /* size per frame*/
  uint16_t st30_frame_idx;  /* current frame index */
  enum st30_tx_frame_status st30_frame_stat;
  int frames_per_sec;

  /* usdt dump */
  int usdt_dump_fd;
  char usdt_dump_path[64];
  int usdt_dumped_frames;

  uint16_t st30_src_port[MTL_SESSION_PORT_MAX]; /* udp port */
  uint16_t st30_dst_port[MTL_SESSION_PORT_MAX]; /* udp port */
  struct st_rfc3550_audio_hdr hdr[MTL_SESSION_PORT_MAX];

  struct st_tx_audio_session_pacing pacing;
  bool calculate_time_cursor;
  bool check_frame_done_time;

  uint16_t sample_size;
  uint16_t sample_num;
  uint32_t pkt_len;           /* data len(byte) for each pkt */
  uint32_t st30_pkt_size;     /* size for each pkt which include the header */
  int st30_total_pkts;        /* total pkts in one frame */
  int st30_pkt_idx;           /* pkt index in current frame */
  uint16_t st30_seq_id;       /* seq id for each pkt */
  uint32_t st30_rtp_time_app; /* record rtp time from app */
  uint32_t st30_rtp_time;     /* record rtp time */

  int stat_build_ret_code;
  int stat_transmit_ret_code;

  struct mt_rtcp_tx* rtcp_tx[MTL_SESSION_PORT_MAX];

  /* stat – port_user_stats is the single source for API-visible counters (monotonic) */
  struct st30_tx_user_stats port_user_stats;
  struct st30_tx_user_stats stat_snapshot; /* for delta computation in stat dump */
  /* internal-only stats */
  uint64_t stat_last_time;
  uint32_t stat_max_next_frame_us;
  uint32_t stat_max_notify_frame_us;
  struct mt_stat_u64 stat_time;
  struct mt_stat_u64 stat_tx_delta;
};

struct st_tx_audio_sessions_mgr {
  struct mtl_main_impl* parent;
  int socket_id;
  int idx;     /* index for current sessions mgr */
  int max_idx; /* max session index */
  struct mt_sch_tasklet_impl* tasklet;

  /* all audio sessions share same ring/queue */
  struct rte_ring* ring[MTL_PORT_MAX];
  struct mt_txq_entry* queue[MTL_PORT_MAX];
  struct st_tx_link tx_link[MTL_PORT_MAX];
  uint64_t tx_hang_detect_time_thresh;

  struct st_tx_audio_session_impl* sessions[ST_SCH_MAX_TX_AUDIO_SESSIONS];
  /* protect session, spin(fast) lock as it call from tasklet aslo */
  rte_spinlock_t mutex[ST_SCH_MAX_TX_AUDIO_SESSIONS]; /* protect session */

  rte_atomic32_t transmitter_started;
  rte_atomic32_t transmitter_clients;

  /* status */
  int stat_pkts_burst;
  int stat_trs_ret_code[MTL_PORT_MAX];
  uint32_t stat_unrecoverable_error;
  uint32_t stat_recoverable_error;
};

struct st_audio_transmitter_impl {
  struct mtl_main_impl* parent;
  struct st_tx_audio_sessions_mgr* mgr;
  struct mt_sch_tasklet_impl* tasklet;
  int idx; /* index for current transmitter */

  struct rte_mbuf* inflight[MTL_PORT_MAX]; /* inflight mbuf */
  int inflight_cnt[MTL_PORT_MAX];          /* for stats */
};

/* tp for every 200ms */
struct st_ra_tp_slot {
  struct st30_rx_tp_meta meta;

  int32_t dpvr_first;
  int64_t dpvr_sum;
  /* Inter-packet time(ns), packet level check */
  int64_t ipt_sum;
};

struct st_ra_tp_stat {
  uint32_t stat_compliant_result[ST_RX_TP_COMPLIANT_MAX];
  struct st_ra_tp_slot slot;
  int32_t tsdf_min;
  int32_t tsdf_max;
  int64_t tsdf_sum;
  uint32_t tsdf_cnt;
};

struct st_rx_audio_tp {
  /* time of the packet in nanoseconds */
  double pkt_time;
  /* time of the packet in sampling */
  double pkt_time_sampling;
  /* Pass Criteria*/
  /* Maximum Delta Packet vs RTP */
  /* in us, 3(1 packetization + 1 transit + 1 jitter) pkt time */
  int32_t dpvr_max_pass_narrow;
  /* in us, 19(1 packetization + 1 transit + 17 jitter) pkt tim */
  int32_t dpvr_max_pass_wide;
  /* Maximum Timestamped Delay Factor */
  int32_t tsdf_max_pass_narrow; /* in us */
  int32_t tsdf_max_pass_wide;   /* in us */

  uint64_t prev_pkt_time[MTL_SESSION_PORT_MAX]; /* ns */

  /* timing info for each frame */
  struct st_ra_tp_slot slot[MTL_SESSION_PORT_MAX];
  /* for the status */
  struct st_ra_tp_stat stat[MTL_SESSION_PORT_MAX];
  uint32_t stat_bursted_cnt[MTL_SESSION_PORT_MAX];

  uint64_t last_parse_time;
};

/* the old packets of an audio or ANC stream since its last new one, see
 * st_rx_sender_restarted() */
struct st_rx_restart {
  uint64_t live_pkts[MTL_SESSION_PORT_MAX]; /* new packets of all ports until then */
  uint32_t tmstamp[MTL_SESSION_PORT_MAX];   /* the port's last old packet */
  uint64_t last_ns[MTL_SESSION_PORT_MAX];   /* when it came */
  int64_t old_ns[MTL_SESSION_PORT_MAX];     /* for how long only old ones came */
};

struct st_rx_audio_session_impl {
  int idx; /* index for current session */
  struct st_rx_audio_sessions_mgr* mgr;
  int socket_id;
  bool attached;
  struct st30_rx_ops ops;
  char ops_name[ST_MAX_NAME_LEN];
  struct st_rx_session_priv priv[MTL_SESSION_PORT_MAX];
  struct st_rx_audio_session_handle_impl* st30_handle;

  bool enable_timing_parser;
  bool enable_timing_parser_stat;
  bool enable_timing_parser_meta;
  struct st_rx_audio_tp* tp;

  enum mtl_port port_maps[MTL_SESSION_PORT_MAX];
  struct mt_rxq_entry* rxq[MTL_SESSION_PORT_MAX];

  uint16_t st30_dst_port[MTL_SESSION_PORT_MAX]; /* udp port */
  bool mcast_joined[MTL_SESSION_PORT_MAX];

  struct st_frame_trans* st30_frames;
  int st30_frames_cnt; /* numbers of frames requested */
  size_t st30_frame_size;
  struct st_frame_trans* st30_cur_frame; /* pointer to current frame */
  int frames_per_sec;

  /* pcap dumper */
  struct mt_rx_pcap pcap[MTL_SESSION_PORT_MAX];

  /* usdt dump */
  int usdt_dump_fd;
  char usdt_dump_path[64];
  int usdt_dumped_frames;

  uint32_t pkt_len;       /* data len(byte) for each pkt */
  uint32_t st30_pkt_size; /* size for each pkt which include the header */
  int st30_total_pkts;    /* total pkts in one frame */
  int session_seq_id;     /* global session seq id to track continuity across redundant */
  int latest_seq_id[MTL_SESSION_PORT_MAX]; /* latest seq id */

  struct st_rx_restart restart;

  uint32_t first_pkt_rtp_ts; /* rtp time stamp for the first pkt */
  uint64_t first_pkt_ptp_ts; /* PTP time stamp for the first pkt */
  int64_t tmstamp;
  size_t frame_recv_size;

  /* positional single-slot frame assembly: packets are placed by their RTP
   * timestamp offset within the open frame and tracked in frame_bitmap. */
  uint32_t rtp_ticks_per_frame; /* media-clock ticks spanning one frame buffer */
  uint32_t samples_per_pkt;     /* sample-clock ticks carried by one packet */
  uint8_t* frame_bitmap;        /* per-pkt received bitmap for the open frame */
  size_t frame_bitmap_size;     /* length of frame_bitmap in bytes */

  /* simulated packet loss for test usage, ST30_RX_FLAG_SIMULATE_PKT_LOSS */
  uint16_t burst_loss_max;
  float sim_loss_rate;
  uint16_t burst_loss_cnt;

  /* st30 rtp info */
  struct rte_ring* st30_rtps_ring;

  struct st30_rx_frame_meta meta; /* only for frame type */

  struct mt_rtcp_rx* rtcp_rx[MTL_SESSION_PORT_MAX];

  /* stat – port_user_stats is the single source for API-visible counters (monotonic) */
  struct st30_rx_user_stats port_user_stats;
  /* of port[].err_packets, for each leg: those that do not fit the ops. The others came
   * late, or found no frame. */
  uint64_t misfits[MTL_SESSION_PORT_MAX];
  uint64_t misfits_seen;     /* of the counters of the session, by its tasklet */
  struct st_rx_media* media; /* of the pipeline, for a session of mtl_session.h */
  struct st30_rx_user_stats stat_snapshot; /* for delta computation in stat dump */
  /* internal-only stats */
  rte_atomic32_t stat_frames_received; /* session-total atomic for cross-thread */
  uint64_t stat_last_time;
  uint32_t stat_max_notify_frame_us;
  /* sustained-busy hysteresis for the unified back-pressure warn line.
   * Single-writer (mt_stat thread). */
  uint32_t stat_consecutive_busy_intervals;
  struct mt_stat_u64 stat_time;
};

struct st_rx_audio_sessions_mgr {
  struct mtl_main_impl* parent;
  int idx;     /* index for current session mgr */
  int max_idx; /* max session index */
  struct mt_sch_tasklet_impl* tasklet;

  struct st_rx_audio_session_impl* sessions[ST_SCH_MAX_RX_AUDIO_SESSIONS];
  /* protect session, spin(fast) lock as it call from tasklet aslo */
  rte_spinlock_t mutex[ST_SCH_MAX_RX_AUDIO_SESSIONS];
};

struct st_tx_ancillary_session_pacing {
  long double frame_time;          /* time of the frame in nanoseconds */
  long double frame_time_sampling; /* time of the frame in sampling(90k) */
  uint64_t cur_epochs;             /* epoch of current frame */
  /* timestamp for rtp header */
  uint32_t rtp_time_stamp;
  /* from the time of the frame to that of its rtp_time_stamp, may wrap */
  uint64_t rtp_delta_ns;
  long double ptp_time_cursor;
  long double tsc_time_cursor; /* in ns, tsc time cursor for packet pacing */
  /* ptp time may onward */
  uint32_t max_onward_epochs;
};

struct st_tx_ancillary_session_impl {
  int idx; /* index for current session */
  int socket_id;
  uint64_t free_deadline_ns; /* see st_tx_drain.h */
  struct st_tx_ancillary_sessions_mgr* mgr;
  struct st40_tx_ops ops;
  char ops_name[ST_MAX_NAME_LEN];

  enum mtl_port port_maps[MTL_SESSION_PORT_MAX];
  struct rte_mempool* mbuf_mempool_hdr[MTL_SESSION_PORT_MAX];
  struct rte_mempool* mbuf_mempool_chain;
  bool tx_mono_pool; /* if reuse tx mono pool */
  bool tx_no_chain;  /* if tx not use chain mbuf */
  /* if the eth dev support chain buff */
  bool eth_has_chain[MTL_SESSION_PORT_MAX];
  /* if the eth dev support ipv4 checksum offload */
  bool eth_ipv4_cksum_offload[MTL_SESSION_PORT_MAX];
  struct rte_mbuf* inflight[MTL_SESSION_PORT_MAX];
  int inflight_cnt[MTL_SESSION_PORT_MAX]; /* for stats */
  struct rte_ring* packet_ring;
  bool active; /* false once no new pools came for a new TX queue */
  int recovery_idx;
  bool second_field;

  /* dedicated queue tx mode */
  struct mt_txq_entry* queue[MTL_SESSION_PORT_MAX];
  struct st_tx_link tx_link[MTL_SESSION_PORT_MAX]; /* of its own queues */
  uint32_t tx_hang_told[MTL_SESSION_PORT_MAX];     /* the hang_id it was told of */
  bool tx_fatal;                           /* told ST_EVENT_FATAL_ERROR, may come back */
  bool shared_queue[MTL_SESSION_PORT_MAX]; /* on the queue of the manager */

  uint32_t max_pkt_len; /* max data len(byte) for each pkt */

  uint16_t st40_frames_cnt; /* numbers of frames requested */
  struct st_frame_trans* st40_frames;
  uint16_t st40_frame_idx; /* current frame index */
  enum st40_tx_frame_status st40_frame_stat;

  uint16_t st40_src_port[MTL_SESSION_PORT_MAX]; /* udp port */
  uint16_t st40_dst_port[MTL_SESSION_PORT_MAX]; /* udp port */
  struct st_rfc8331_anc_hdr hdr[MTL_SESSION_PORT_MAX];

  struct st_tx_ancillary_session_pacing pacing;
  bool calculate_time_cursor;
  bool check_frame_done_time;
  struct st_fps_timing fps_tm;

  uint16_t st40_seq_id;     /* seq id for each pkt */
  uint16_t st40_ext_seq_id; /* ext seq id for each pkt */
  int st40_total_pkts;      /* total pkts in one frame */
  int st40_pkt_idx;         /* pkt index in current frame */
  int st40_anc_idx;         /* ANC packet index inside current frame */
  int st40_rtp_time;        /* record rtp time */

  bool split_payload; /* force one ANC per RTP packet */

#ifdef MTL_SIMULATE_PACKET_DROPS
  /* test-only mutation state — compiled out in release builds */
  struct st40_tx_test_config test;
  uint16_t test_frames_left;
  bool test_frame_active;
  bool test_seq_gap_fired;
  enum mtl_session_port test_seq_gap_target_port;
  uint16_t test_seq_gap_remaining;
  uint16_t test_seq_gap_size;
  uint16_t test_seq_gap_plan_idx;
#endif

  int stat_build_ret_code;

  struct mt_rtcp_tx* rtcp_tx[MTL_SESSION_PORT_MAX];

  /* stat – port_user_stats is the single source for API-visible counters (monotonic) */
  struct st40_tx_user_stats port_user_stats;
  struct st40_tx_user_stats stat_snapshot; /* for delta computation in stat dump */
  /* internal-only stats */
  uint64_t stat_last_time;
  uint32_t stat_max_next_frame_us;
  uint32_t stat_max_notify_frame_us;
  struct mt_stat_u64 stat_time;
};

struct st_tx_ancillary_sessions_mgr {
  struct mtl_main_impl* parent;
  int socket_id;
  int idx;     /* index for current sessions mgr */
  int max_idx; /* max session index */
  struct mt_sch_tasklet_impl* tasklet;

  /* all anc sessions share same ring/queue */
  struct rte_ring* ring[MTL_PORT_MAX];
  struct mt_txq_entry* queue[MTL_PORT_MAX];
  struct st_tx_link tx_link[MTL_PORT_MAX];
  uint64_t tx_hang_detect_time_thresh;

  struct st_tx_ancillary_session_impl* sessions[ST_MAX_TX_ANC_SESSIONS];
  /* protect session, spin(fast) lock as it call from tasklet aslo */
  rte_spinlock_t mutex[ST_MAX_TX_ANC_SESSIONS];

  rte_atomic32_t transmitter_started;
  rte_atomic32_t transmitter_clients;

  /* status */
  int stat_pkts_burst;

  int stat_trs_ret_code[MTL_PORT_MAX];
};

/* Frame slot state machine for ST40_TYPE_FRAME_LEVEL transport pool. */
enum st_rx_anc_slot_state {
  ST_RX_ANC_SLOT_FREE = 0,  /* available for next frame */
  ST_RX_ANC_SLOT_RECEIVING, /* currently being assembled */
  ST_RX_ANC_SLOT_PENDING,   /* waiting for late marker from redundant port */
  ST_RX_ANC_SLOT_READY,     /* assembly complete, awaiting notify_frame_ready */
  ST_RX_ANC_SLOT_IN_USER,   /* delivered to app via notify_frame_ready */
};

/* Transport-owned ANC frame buffer slot (mirrors st_frame_trans / st30_frames). */
struct st_rx_anc_frame_slot {
  uint8_t* udw_buf; /* size = ops.framebuff_size */
  size_t udw_buf_size;
  struct st40_meta meta[ST40_MAX_META];
  struct st40_rx_frame_meta cur_meta; /* assembled meta delivered to app */
  _Atomic enum st_rx_anc_slot_state state;
  uint16_t idx;
  uint32_t rtp_timestamp;   /* RTP timestamp for this frame */
  uint32_t udw_buffer_fill; /* bytes written so far into udw_buf */
  uint16_t meta_num;        /* populated entries in meta[] */
  uint16_t pkts_total;      /* RTP packets accepted into this frame */
  uint16_t pkts_recv[MTL_SESSION_PORT_MAX];
  uint64_t receive_timestamp; /* earliest hw rx ts seen */
  bool interlaced;
  bool second_field;
  bool rtp_marker;
  /* per-frame seq tracking (session range + per-port deltas) */
  uint16_t seq_base;       /* the first seq_id of the frame that came */
  uint16_t seq_max_offset; /* from there to the last one */
  bool seq_base_valid;
  int32_t port_last_seq[MTL_SESSION_PORT_MAX];  /* -1 = none seen yet */
  uint32_t port_seq_lost[MTL_SESSION_PORT_MAX]; /* per-port intra-frame gaps */
  bool port_seq_discont[MTL_SESSION_PORT_MAX];  /* per-port discont flag */
  int32_t next_frame_seq; /* first seq of the frame after, -1 when not seen */
  bool anc_refused;       /* an ANC packet was damaged or found no room */
  bool rest;              /* the frame went to the app before, without these packets */
  uint64_t wait_until;    /* how long it waits for the other port, 0 = does not */
};

struct st_rx_ancillary_session_impl {
  int idx; /* index for current session */
  int socket_id;
  struct st_rx_ancillary_sessions_mgr* mgr;
  bool attached;
  struct st40_rx_ops ops;
  bool interlace_auto;
  bool interlace_detected;
  bool interlace_interlaced;
  char ops_name[ST_MAX_NAME_LEN];
  struct st_rx_session_priv priv[MTL_SESSION_PORT_MAX];
  struct st_rx_ancillary_session_handle_impl* st40_handle;

  enum mtl_port port_maps[MTL_SESSION_PORT_MAX];
  struct mt_rxq_entry* rxq[MTL_SESSION_PORT_MAX];
  struct rte_ring* packet_ring;

  /* Frame-mode (ST40_TYPE_FRAME_LEVEL) slot pool — owned by transport.
   * Allocated only when ops.type == ST40_TYPE_FRAME_LEVEL.
   * In RTP_LEVEL mode these stay NULL/0 and the packet_ring path is used. */
  struct st_rx_anc_frame_slot* frame_slots;
  uint16_t frame_slots_cnt;
  /* inflight/pending dance for cross-port redundancy assembly. */
  struct st_rx_anc_frame_slot* anc_inflight_slot;
  struct st_rx_anc_frame_slot* anc_pending_slot;
  /* to find the lost start of a frame: the marker of the last frame, the shortest
   * distance of two frames without a gap between them, and the packets without a slot */
  bool anc_end_valid;
  uint16_t anc_end_seq;
  uint32_t anc_end_tmstamp;
  uint32_t anc_frame_ticks; /* 0: not known yet */
  uint32_t anc_no_slot_tmstamp;
  uint32_t anc_no_slot_pkts;                   /* of this tmstamp */
  uint16_t anc_port_seq[MTL_SESSION_PORT_MAX]; /* of the last packet, also an old one */
  uint64_t stat_assemble_dispatched;           /* count of pkts routed to FRAME_LEVEL */
  uint64_t stat_anc_frames_ready;              /* frames handed to notify_frame_ready */
  uint64_t stat_anc_frames_dropped;            /* frame slot pool exhausted */
  uint64_t stat_pkts_no_slot;                  /* the same, since the attach */
  uint64_t stat_anc_pkt_parse_err;             /* malformed UDW / parity / checksum */

  uint16_t st40_dst_port[MTL_SESSION_PORT_MAX]; /* udp port */
  bool mcast_joined[MTL_SESSION_PORT_MAX];
  int session_seq_id; /* global session seq id to track continuity across redundant */
  int latest_seq_id[MTL_SESSION_PORT_MAX]; /* latest seq id */

  struct st_rx_restart restart;

  /* Lightweight per-frame bitmap for cross-port late arrival detection.
   * Ancillary frames are small (typically 1-10 pkts), so a uint64_t covers
   * up to ST_RX_ANC_BITMAP_BITS packets per frame. Packets beyond that
   * fall back to watermark-only filtering.
   * `cur` tracks the current frame; `prev` is moved aside when the timestamp
   * advances so late packets from the redundant port can still be deduped. */
#define ST_RX_ANC_BITMAP_BITS (sizeof(uint64_t) * 8)
  struct anc_window {
    uint64_t bitmap;   /* 1 bit per seq offset within the frame */
    uint32_t tmstamp;  /* timestamp this bitmap belongs to */
    uint16_t base_seq; /* first seq_id of this frame */
    bool valid;        /* false until first frame is established */
  } anc_window_cur, anc_window_prev;

  /* Per-port last accepted F bits and matching timestamp, used to detect
   * cross-port F-bit divergence (SMPTE 2110-40 producer violation).
   * last_f_bits[] uses 0xff as sentinel meaning "unset". */
  uint8_t last_f_bits[MTL_SESSION_PORT_MAX];
  uint32_t last_f_tmstamp[MTL_SESSION_PORT_MAX];
  uint64_t f_mismatch_warn_last_ns; /* rate-limit warn emission */
  /* internal-only debug counter for F-bit mismatches (not exposed in public API,
   * surfaced only in periodic err() log). */
  uint64_t stat_internal_field_bit_mismatch;
  uint64_t stat_internal_field_bit_mismatch_snap;

  struct mt_rtcp_rx* rtcp_rx[MTL_SESSION_PORT_MAX];

  int64_t tmstamp;
  int64_t prev_tmstamp; /* immediately previous frame timestamp */
  /* stat – port_user_stats is the single source for API-visible counters (monotonic) */
  struct st40_rx_user_stats port_user_stats;
  /* of port[].err_packets, for each leg: those that do not fit the ops. The others came
   * late, or found no frame. */
  uint64_t misfits[MTL_SESSION_PORT_MAX];
  uint64_t misfits_seen;     /* of the counters of the session, by its tasklet */
  struct st_rx_media* media; /* of the pipeline, for a session of mtl_session.h */
  struct st40_rx_user_stats stat_snapshot; /* for delta computation in stat dump */
  /* internal-only stats */
  rte_atomic32_t stat_frames_received; /* session-total atomic for cross-thread */
  uint64_t stat_last_time;
  uint32_t stat_max_notify_us;
  /* sustained-busy hysteresis for the unified back-pressure warn line.
   * Single-writer (mt_stat thread). */
  uint32_t stat_consecutive_busy_intervals;
  struct mt_stat_u64 stat_time;
};

struct st_rx_ancillary_sessions_mgr {
  struct mtl_main_impl* parent;
  int idx;     /* index for current session mgr */
  int max_idx; /* max session index */
  struct mt_sch_tasklet_impl* tasklet;

  struct st_rx_ancillary_session_impl* sessions[ST_MAX_RX_ANC_SESSIONS];
  /* protect session, spin(fast) lock as it call from tasklet aslo */
  rte_spinlock_t mutex[ST_MAX_RX_ANC_SESSIONS];
};

struct st_ancillary_transmitter_impl {
  struct mtl_main_impl* parent;
  struct st_tx_ancillary_sessions_mgr* mgr;
  struct mt_sch_tasklet_impl* tasklet;
  int idx; /* index for current transmitter */

  struct rte_mbuf* inflight[MTL_PORT_MAX]; /* inflight mbuf */
  int inflight_cnt[MTL_PORT_MAX];          /* for stats */
};

struct st22_get_encoder_request {
  enum st_plugin_device device;
  struct st22_encoder_create_req req;

  void* priv;
  struct st22_encode_frame_meta* (*get_frame)(void* priv);
  int (*wake_block)(void* priv);
  int (*set_block_timeout)(void* priv, uint64_t timedwait_ns);
  int (*put_frame)(void* priv, struct st22_encode_frame_meta* frame, int result);
  int (*dump)(void* priv);
};

struct st22_get_decoder_request {
  enum st_plugin_device device;
  struct st22_decoder_create_req req;

  void* priv;
  struct st22_decode_frame_meta* (*get_frame)(void* priv);
  int (*wake_block)(void* priv);
  int (*set_block_timeout)(void* priv, uint64_t timedwait_ns);
  int (*put_frame)(void* priv, struct st22_decode_frame_meta* frame, int result);
  int (*dump)(void* priv);
};

struct st20_get_converter_request {
  enum st_plugin_device device;
  struct st20_converter_create_req req;

  void* priv;
  struct st20_convert_frame_meta* (*get_frame)(void* priv);
  int (*put_frame)(void* priv, struct st20_convert_frame_meta* frame, int result);
  int (*dump)(void* priv);
};

struct st22_encode_session_impl {
  int idx;
  void* parent; /* point to struct st22_encode_dev_impl */
  st22_encode_priv session;
  enum mt_handle_type type; /* for sanity check */

  size_t codestream_max_size;

  struct st22_get_encoder_request req;
};

struct st22_encode_dev_impl {
  enum mt_handle_type type; /* for sanity check */
  struct mtl_main_impl* parent;
  int idx;
  char name[ST_MAX_NAME_LEN];
  struct st22_encoder_dev dev;
  rte_atomic32_t ref_cnt;
  struct st_dl_plugin_impl* owner; /* NULL if the app registered it */
  struct st22_encode_session_impl sessions[ST_MAX_SESSIONS_PER_ENCODER];
};

struct st22_decode_session_impl {
  int idx;
  void* parent; /* point to struct st22_decode_dev_impl */
  st22_decode_priv session;
  enum mt_handle_type type; /* for sanity check */

  struct st22_get_decoder_request req;
};

struct st22_decode_dev_impl {
  enum mt_handle_type type; /* for sanity check */
  struct mtl_main_impl* parent;
  int idx;
  char name[ST_MAX_NAME_LEN];
  struct st22_decoder_dev dev;
  rte_atomic32_t ref_cnt;
  struct st_dl_plugin_impl* owner; /* NULL if the app registered it */
  struct st22_decode_session_impl sessions[ST_MAX_SESSIONS_PER_DECODER];
};

struct st20_convert_session_impl {
  int idx;
  void* parent; /* point to struct st20_convert_dev_impl */
  st20_convert_priv session;
  enum mt_handle_type type; /* for sanity check */

  struct st20_get_converter_request req;
};

struct st20_convert_dev_impl {
  enum mt_handle_type type; /* for sanity check */
  struct mtl_main_impl* parent;
  int idx;
  char name[ST_MAX_NAME_LEN];
  struct st20_converter_dev dev;
  rte_atomic32_t ref_cnt;
  struct st_dl_plugin_impl* owner; /* NULL if the app registered it */
  struct st20_convert_session_impl sessions[ST_MAX_SESSIONS_PER_CONVERTER];
};

struct st_dl_plugin_impl {
  int idx;
  char path[PATH_MAX];
  void* dl_handle;
  st_plugin_create_fn create;
  st_plugin_priv handle;
  st_plugin_free_fn free;
  struct st_plugin_meta meta;
  bool closing; /* its devs grant no new sessions */
  bool loading; /* create_fn not returned yet, guarded by the mgr plugins_lock */
};

struct st_plugin_mgr {
  pthread_mutex_t lock; /* lock for encode_devs/decode_devs */
  struct st22_encode_dev_impl* encode_devs[ST_MAX_ENCODER_DEV];
  struct st22_decode_dev_impl* decode_devs[ST_MAX_DECODER_DEV];
  struct st20_convert_dev_impl* convert_devs[ST_MAX_CONVERTER_DEV];
  pthread_mutex_t plugins_lock; /* lock for plugins */
  struct st_dl_plugin_impl* plugins[ST_MAX_DL_PLUGINS];
  int plugins_nb;
};

/* IMPORTANT: After *_free returns this->impl is dangling memory.
 * Access it ONLY through MT_HANDLE_GUARD which atomically rejects
 * post-destroy callers via the destroying gate. */
struct st_tx_video_session_handle_impl {
  struct mtl_main_impl* parent;
  enum mt_handle_type type;
  struct mtl_sch_impl* sch; /* the sch this session attached */
  int quota_mbs;            /* data quota for this session */
  struct st_tx_video_session_impl* impl;
  /* Lifecycle gate (mt_handle_guard.h). Wrapper is intentionally never freed. */
  _Atomic uint32_t lc_destroying;
  _Atomic uint32_t lc_refcnt;
};

/* See note on st_tx_video_session_handle_impl re: ->impl lifetime. */
struct st22_tx_video_session_handle_impl {
  struct mtl_main_impl* parent;
  enum mt_handle_type type;
  struct mtl_sch_impl* sch; /* the sch this session attached */
  int quota_mbs;            /* data quota for this session */
  struct st_tx_video_session_impl* impl;
  _Atomic uint32_t lc_destroying;
  _Atomic uint32_t lc_refcnt;
};

/* See note on st_tx_video_session_handle_impl re: ->impl lifetime. */
struct st_tx_audio_session_handle_impl {
  struct mtl_main_impl* parent;
  enum mt_handle_type type;
  struct mtl_sch_impl* sch; /* the sch this session attached */
  int quota_mbs;            /* data quota for this session */
  struct st_tx_audio_session_impl* impl;
  _Atomic uint32_t lc_destroying;
  _Atomic uint32_t lc_refcnt;
};

/* See note on st_tx_video_session_handle_impl re: ->impl lifetime. */
struct st_tx_ancillary_session_handle_impl {
  struct mtl_main_impl* parent;
  enum mt_handle_type type;
  struct mtl_sch_impl* sch; /* the sch this session attached */
  int quota_mbs;            /* data quota for this session */
  struct st_tx_ancillary_session_impl* impl;
  _Atomic uint32_t lc_destroying;
  _Atomic uint32_t lc_refcnt;
};

/* See note on st_tx_video_session_handle_impl re: ->impl lifetime. */
struct st_rx_video_session_handle_impl {
  struct mtl_main_impl* parent;
  enum mt_handle_type type;
  struct mtl_sch_impl* sch; /* the sch this session attached */
  int quota_mbs;            /* data quota for this session */
  struct st_rx_video_session_impl* impl;
  _Atomic uint32_t lc_destroying;
  _Atomic uint32_t lc_refcnt;
};

/* See note on st_tx_video_session_handle_impl re: ->impl lifetime. */
struct st22_rx_video_session_handle_impl {
  struct mtl_main_impl* parent;
  enum mt_handle_type type;
  struct mtl_sch_impl* sch; /* the sch this session attached */
  int quota_mbs;            /* data quota for this session */
  struct st_rx_video_session_impl* impl;
  _Atomic uint32_t lc_destroying;
  _Atomic uint32_t lc_refcnt;
};

/* See note on st_tx_video_session_handle_impl re: ->impl lifetime. */
struct st_rx_audio_session_handle_impl {
  struct mtl_main_impl* parent;
  enum mt_handle_type type;
  struct mtl_sch_impl* sch; /* the sch this session attached */
  int quota_mbs;            /* data quota for this session */
  struct st_rx_audio_session_impl* impl;
  _Atomic uint32_t lc_destroying;
  _Atomic uint32_t lc_refcnt;
};

/* See note on st_tx_video_session_handle_impl re: ->impl lifetime. */
struct st_rx_ancillary_session_handle_impl {
  struct mtl_main_impl* parent;
  enum mt_handle_type type;
  struct mtl_sch_impl* sch; /* the sch this session attached */
  int quota_mbs;            /* data quota for this session */
  struct st_rx_ancillary_session_impl* impl;
  _Atomic uint32_t lc_destroying;
  _Atomic uint32_t lc_refcnt;
};

static inline bool st20_is_frame_type(enum st20_type type) {
  if ((type == ST20_TYPE_FRAME_LEVEL) || (type == ST20_TYPE_SLICE_LEVEL))
    return true;
  else
    return false;
}

#endif
