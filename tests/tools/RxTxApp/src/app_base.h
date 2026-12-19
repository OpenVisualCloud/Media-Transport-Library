/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2022 Intel Corporation
 */

#ifdef APP_HAS_SDL2
#include <SDL2/SDL.h>
#endif
#ifdef APP_HAS_SDL2_TTF
#include <SDL2/SDL_ttf.h>
#endif
#include <errno.h>
#include <mtl/experimental/st20_combined_api.h>
#include <mtl/st20_api.h>
#include <mtl/st30_api.h>
#include <mtl/st30_pipeline_api.h>
#include <mtl/st40_api.h>
#include <mtl/st40_pipeline_api.h>
#include <mtl/st_pipeline_api.h>
#include <pcap.h>
#include <pthread.h>
#include <signal.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "app_platform.h"
#include "fmt.h"
#include "parse_json.h"

#ifndef _ST_APP_BASE_HEAD_H_
#define _ST_APP_BASE_HEAD_H_

#define ST_APP_MAX_TX_VIDEO_SESSIONS (180)
#define ST_APP_MAX_RX_VIDEO_SESSIONS (180)

#define ST_APP_MAX_TX_AUDIO_SESSIONS (1024)
#define ST_APP_MAX_RX_AUDIO_SESSIONS (1024)

#define ST_APP_MAX_TX_ANC_SESSIONS (180)
#define ST_APP_MAX_RX_ANC_SESSIONS (180)

/* ST 2110-41 data item size, fits one packet at frame and RTP level, multiple of 4 */
#define ST_APP_FMD_CHUNK_BYTES (1024)
/* ST 2110-41: the 1460 bytes UDP size limit minus the UDP header */
#define ST_APP_FMD_MAX_RTP_BYTES (1452)
/* ST 2110-41: a sender sends a packet at least every 500 ms */
#define ST_APP_FMD_MAX_GAP_NS (500 * (uint64_t)NS_PER_MS)
/* the largest fastmetadata_frame_every: one data item each minute at 60 fps */
#define ST_APP_FMD_FRAME_EVERY_MAX (3600)

#define ST_APP_MAX_LCORES (48) /* follows MT_MAX_SCH_NUM, indexed by sch idx */

#define ST_APP_DEFAULT_FB_CNT (3)

#define ST_APP_USER_CLOCK_DEFAULT_OFFSET (10 * NS_PER_MS) /* 10ms */

#define ST_APP_EXPECT_NEAR(val, expect, delta) \
  ((val > (expect - delta)) && (val < (expect + delta)))

#ifndef NS_PER_S
#define NS_PER_S (1000000000)
#endif

#ifndef NS_PER_US
#define NS_PER_US (1000)
#endif

#ifndef NS_PER_MS
#define NS_PER_MS (1000 * 1000)
#endif

#define ST_MAX(a, b) ((a) > (b) ? (a) : (b))
#define ST_MIN(a, b) ((a) < (b) ? (a) : (b))

struct st_display {
  char name[36];
#ifdef APP_HAS_SDL2
  SDL_Window* window;
  SDL_Renderer* renderer;
  SDL_Texture* texture;
  SDL_PixelFormatEnum fmt;
  SDL_Rect msg_rect;
#endif
#ifdef APP_HAS_SDL2_TTF
  TTF_Font* font;
#endif
  int window_w;
  int window_h;
  int pixel_w;
  int pixel_h;
  void* front_frame;
  int front_frame_size;
  uint32_t last_time;
  uint32_t frame_cnt;
  double fps;

  pthread_t display_thread;
  bool display_thread_stop;
  pthread_cond_t display_wake_cond;
  pthread_mutex_t display_wake_mutex;
  pthread_mutex_t display_frame_mutex;
};

struct st_user_time {
  uint64_t base_tai_time;
  pthread_mutex_t base_tai_time_mutex;
  /* signed: a negative offset starts the pacing clock in the past */
  int64_t user_time_offset;
};

struct st_app_frameinfo {
  bool used;
  bool second_field;
  uint16_t lines_ready;
};

/* the file a fast metadata TX sends, RX compares every data item against it */
struct st_app_fmd_ref {
  uint8_t* data;
  size_t size;
  int64_t next; /* offset of the chunk expected next, -1 until synced */
};

struct st_app_tx_video_session {
  int idx;
  mtl_handle st;
  st20_tx_handle handle;
  int handle_sch_idx;

  struct st_app_context* ctx;

  uint16_t framebuff_cnt;
  uint16_t framebuff_producer_idx;
  uint16_t framebuff_consumer_idx;
  struct st_tx_frame* framebuffs;
  bool sha_check;

  pcap_t* st20_pcap;
  bool st20_pcap_input;

  char st20_source_url[ST_APP_URL_MAX_LEN];
  uint8_t* st20_source_begin;
  uint8_t* st20_source_end;
  uint8_t* st20_frame_cursor;
  int st20_source_fd;
  bool st20_frames_copied;

  int st20_frame_size;
  bool st20_second_field;
  struct st20_pgroup st20_pg;
  uint16_t lines_per_slice;

  int width;
  int height;
  bool interlaced;
  bool second_field;
  bool single_line;
  bool slice;
  bool enable_vsync;
  uint8_t num_port;
  uint64_t last_stat_time_ns;

  /* rtp mode info */
  bool st20_rtp_input;
  int st20_pkts_in_line;  /* GPM only, number of packets per each line, 4 for 1080p */
  int st20_bytes_in_line; /* bytes per line, 4800 for 1080p yuv422 10bit */
  uint32_t
      st20_pkt_data_len; /* data len(byte) for each pkt, 1200 for 1080p yuv422 10bit */
  struct st20_rfc4175_rtp_hdr st20_rtp_base;
  int st20_total_pkts;  /* total pkts in one frame, ex: 4320 for 1080p */
  int st20_pkt_idx;     /* pkt index in current frame */
  uint32_t st20_seq_id; /* seq id in current frame */
  uint32_t st20_rtp_tmstamp;
  uint8_t payload_type;
  bool user_pacing;
  bool exact_user_pacing;
  uint64_t user_pacing_epoch; /* epoch index of the next frame, 0 until anchored */

  double expect_fps;
  uint64_t stat_frame_first_tx_time;
  uint32_t st20_frame_done_cnt;
  uint32_t st20_packet_done_cnt;

  pthread_t st20_app_thread;
  bool st20_app_thread_stop;
  pthread_cond_t st20_wake_cond;
  pthread_mutex_t st20_wake_mutex;

  struct st_display* display;
  int lcore;
};

struct st_app_tx_audio_session {
  int idx;
  st30_tx_handle handle;

  uint16_t framebuff_cnt;
  uint16_t framebuff_producer_idx;
  uint16_t framebuff_consumer_idx;
  struct st_tx_frame* framebuffs;

  int st30_frame_done_cnt;
  int st30_packet_done_cnt;

  char st30_source_url[ST_APP_URL_MAX_LEN + 1];
  int st30_source_fd;
  pcap_t* st30_pcap;
  bool st30_pcap_input;
  bool st30_rtp_input;
  uint8_t* st30_source_begin;
  uint8_t* st30_source_end;
  uint8_t* st30_frame_cursor; /* cursor to current frame */
  int st30_frame_size;
  int pkt_len;
  pthread_t st30_app_thread;
  bool st30_app_thread_stop;
  pthread_cond_t st30_wake_cond;
  pthread_mutex_t st30_wake_mutex;
  uint32_t st30_rtp_tmstamp;
  uint16_t st30_seq_id;
  enum st30_sampling sampling;
};

struct st_app_tx_anc_session {
  struct st_app_context* ctx;

  int idx;
  st40_tx_handle handle;

  uint16_t framebuff_cnt;

  uint64_t frame_num;
  double frame_time;
  uint64_t local_tai_base_time;
  struct st_user_time* user_time;

  uint16_t framebuff_producer_idx;
  uint16_t framebuff_consumer_idx;
  struct st_tx_frame* framebuffs;

  uint32_t st40_frame_done_cnt;
  uint32_t st40_packet_done_cnt;

  char st40_source_url[ST_APP_URL_MAX_LEN + 1];
  int st40_source_fd;
  pcap_t* st40_pcap;
  bool st40_pcap_input;
  bool st40_rtp_input;
  uint8_t st40_payload_type;
  bool st40_fmd;
  uint32_t st40_fmd_dit;
  uint8_t st40_fmd_k_bit;
  uint8_t* st40_source_begin;
  uint8_t* st40_source_end;
  uint8_t* st40_frame_cursor; /* cursor to current frame */
  pthread_t st40_app_thread;
  bool st40_app_thread_stop;
  pthread_cond_t st40_wake_cond;
  pthread_mutex_t st40_wake_mutex;
  uint32_t st40_rtp_tmstamp;
  uint32_t st40_seq_id;
};

struct st_app_rx_video_session {
  int idx;
  mtl_handle st;
  st20_rx_handle handle;
  st20rc_rx_handle st20r_handle; /* for st20r */
  int framebuff_cnt;
  int st20_frame_size;
  bool slice;
  uint8_t num_port;
  uint64_t last_stat_time_ns;
  bool sha_check;

  char st20_dst_url[ST_APP_URL_MAX_LEN];
  int st20_dst_fb_cnt; /* the count of received fbs will be saved to file */
  int st20_dst_fd;
  uint8_t* st20_dst_begin;
  uint8_t* st20_dst_end;
  uint8_t* st20_dst_cursor;

  /* frame info */
  uint16_t framebuff_producer_idx;
  uint16_t framebuff_consumer_idx;
  struct st_rx_frame* framebuffs;

  /* rtp info */
  uint32_t st20_last_tmstamp;
  struct st20_pgroup st20_pg;
  struct user_pgroup user_pg;
  int width;
  int height;
  bool interlaced;

  /* stat */
  int stat_frame_received;
  uint64_t stat_last_time;
  int stat_frame_total_received;
  uint64_t stat_frame_first_rx_time;
  double expect_fps;

  pthread_t st20_app_thread;
  pthread_cond_t st20_wake_cond;
  pthread_mutex_t st20_wake_mutex;
  bool st20_app_thread_stop;

  struct st_display* display;
  uint32_t pcapng_max_pkts;

  bool measure_latency;
  uint64_t stat_latency_us_sum;
};

struct st_app_rx_audio_session {
  int idx;
  st30_rx_handle handle;
  int framebuff_cnt;
  int st30_frame_size;
  int pkt_len;

  char st30_ref_url[ST_APP_URL_MAX_LEN + 1];
  int st30_ref_fd;
  uint8_t* st30_ref_begin;
  uint8_t* st30_ref_end;
  uint8_t* st30_ref_cursor;
  int st30_ref_err;

  int st30_dump_time_s;
  int st30_dump_fd;
  char st30_dump_url[ST_APP_URL_MAX_LEN];
  uint8_t* st30_dump_begin;
  uint8_t* st30_dump_end;
  uint8_t* st30_dump_cursor;

  pthread_t st30_app_thread;
  pthread_cond_t st30_wake_cond;
  pthread_mutex_t st30_wake_mutex;
  bool st30_app_thread_stop;

  /* stat */
  int stat_frame_total_received;
  uint64_t stat_frame_first_rx_time;
  double expect_fps;
  uint32_t stat_dump_cnt;

  bool enable_timing_parser_meta;
  uint32_t stat_compliant_result[ST_RX_TP_COMPLIANT_MAX];
  int32_t ipt_max;
};

struct st_app_rx_anc_session {
  int idx;
  st40_rx_handle handle;
  pthread_t st40_app_thread;
  pthread_cond_t st40_wake_cond;
  pthread_mutex_t st40_wake_mutex;
  bool st40_app_thread_stop;

  bool st40_fmd;
  int st40_fmd_dit;   /* -1: not checked */
  int st40_fmd_k_bit; /* -1: not checked */
  struct st_app_fmd_ref st40_fmd_ref;
  int st40_fmd_last_seq; /* -1 until the first packet */
  uint64_t st40_fmd_last_rx_time;
  uint64_t st40_fmd_max_gap_ns;

  /* stat */
  int stat_frame_total_received;
  int stat_pkt_invalid;     /* RTP packets that failed validation */
  int stat_pkt_seq_discont; /* RTP packets whose seq does not follow the last one */
  uint64_t stat_frame_first_rx_time;
};

struct st22_app_tx_session {
  int idx;
  st22_tx_handle handle;

  int width;
  int height;
  enum st22_type type;
  int bpp;
  size_t bytes_per_frame;

  struct st_app_context* ctx;
  mtl_handle st;

  uint16_t framebuff_cnt;
  uint16_t framebuff_producer_idx;
  uint16_t framebuff_consumer_idx;
  struct st_tx_frame* framebuffs;

  pthread_cond_t wake_cond;
  pthread_mutex_t wake_mutex;

  bool st22_app_thread_stop;
  pthread_t st22_app_thread;
  char st22_source_url[ST_APP_URL_MAX_LEN];
  int st22_source_fd;
  uint8_t* st22_source_begin;
  uint8_t* st22_source_end;
  uint8_t* st22_frame_cursor;

  int fb_send;
};

struct st22_app_rx_session {
  int idx;
  st22_rx_handle handle;
  int width;
  int height;
  int bpp;
  size_t bytes_per_frame;

  uint16_t framebuff_cnt;
  uint16_t framebuff_producer_idx;
  uint16_t framebuff_consumer_idx;
  struct st_rx_frame* framebuffs;

  pthread_cond_t wake_cond;
  pthread_mutex_t wake_mutex;

  bool st22_app_thread_stop;
  pthread_t st22_app_thread;
  int fb_decoded;

  char st22_dst_url[ST_APP_URL_MAX_LEN];
  int st22_dst_fb_cnt; /* the count of received fbs will be saved to file */
  int st22_dst_fd;
  uint8_t* st22_dst_begin;
  uint8_t* st22_dst_end;
  uint8_t* st22_dst_cursor;
};

struct st_app_tx_st22p_session {
  int idx;
  st22p_tx_handle handle;
  mtl_handle st;
  int framebuff_cnt;
  int st22p_frame_size;
  int width;
  int height;

  char st22p_source_url[ST_APP_URL_MAX_LEN];
  uint8_t* st22p_source_begin;
  uint8_t* st22p_source_end;
  uint8_t* st22p_frame_cursor;
  int st22p_source_fd;

  struct st_display* display;
  double expect_fps;

  pthread_t st22p_app_thread;
  bool st22p_app_thread_stop;
};

struct st_app_tx_st40p_session {
  struct st_app_context* ctx;

  int idx;
  st40p_tx_handle handle;
  mtl_handle st;
  int framebuff_cnt;

  st_json_st40p_session_t* st40p;

  char st40p_source_url[ST_APP_URL_MAX_LEN];
  uint8_t* st40p_source_begin;
  uint8_t* st40p_source_end;
  uint8_t* st40p_frame_cursor;

  double expect_fps;
  double frame_time;
  uint64_t frame_num;
  uint64_t local_tai_base_time;
  struct st_user_time* user_time;

  size_t udw_payload_limit;
  bool st40p_fmd;
  int fmd_frame_every;   /* one data item each fmd_frame_every frames */
  uint64_t fmd_first_ns; /* the app clock of the first data item */
  uint64_t fmd_items;

  pthread_t st40p_app_thread;
  bool st40p_app_thread_stop;

  int fb_send;
  int fb_send_done;
};

struct st_app_rx_st40p_session {
  struct st_app_context* ctx;
  int idx;
  mtl_handle st;
  st40p_rx_handle handle;
  int framebuff_cnt;

  pthread_t st40p_app_thread;
  pthread_cond_t st40p_wake_cond;
  pthread_mutex_t st40p_wake_mutex;
  bool st40p_app_thread_stop;

  bool st40p_fmd;
  int st40p_fmd_dit;   /* -1: not checked */
  int st40p_fmd_k_bit; /* -1: not checked */
  struct st_app_fmd_ref st40p_fmd_ref;
  uint64_t st40p_fmd_last_rx_time;
  uint64_t st40p_fmd_max_gap_ns;
  uint64_t st40p_fmd_gap_limit_ns;

  /* stat */
  int stat_frame_total_received;
  int stat_frame_invalid; /* fast metadata data items that failed validation */
  uint64_t stat_frame_first_rx_time;
  int stat_frame_seq_discont;
  int stat_frame_marker_missing;
  uint32_t stat_seq_lost_total;
  double expect_fps;
};

struct st_app_rx_st22p_session {
  int idx;
  mtl_handle st;
  st22p_rx_handle handle;
  int framebuff_cnt;
  int st22p_frame_size;
  bool slice;
  int width;
  int height;

  /* stat */
  int stat_frame_received;
  uint64_t stat_last_time;
  int stat_frame_total_received;
  uint64_t stat_frame_first_rx_time;
  double expect_fps;

  pthread_t st22p_app_thread;
  bool st22p_app_thread_stop;

  struct st_display* display;
  uint32_t pcapng_max_pkts;

  bool measure_latency;
  uint64_t stat_latency_us_sum;
};

struct st_app_tx_st20p_session {
  struct st_app_context* ctx;

  int idx;
  st20p_tx_handle handle;
  mtl_handle st;
  int framebuff_cnt;
  int st20p_frame_size;
  int width;
  int height;
  uint8_t num_port;
  uint64_t last_stat_time_ns;
  bool sha_check;
  /* for now used only with user pacing to keep track of the frame timestamps */
  uint64_t frame_num;
  uint64_t local_tai_base_time;
  struct st_user_time* user_time;

  char st20p_source_url[ST_APP_URL_MAX_LEN];
  uint8_t* st20p_source_begin;
  uint8_t* st20p_source_end;
  uint8_t* st20p_frame_cursor;
  int st20p_source_fd;
  int st20p_source_node; /* >= 0: the source in anonymous memory preferring this node */
  bool st20p_frames_copied;

  /* fused: the file frame is converted block by block into the wire frame */
  bool fused;
  struct st_frame st20p_src_block; /* fmt, width and linesize[] of a block */
  size_t st20p_src_plane_offset[ST_MAX_PLANES];
  size_t st20p_block_plane_offset[ST_MAX_PLANES];
  uint8_t* st20p_block_buf;
  uint64_t st20p_convert_fail_cnt; /* frames dropped by a failed block convert */

  struct st_display* display;
  double expect_fps;

  pthread_t st20p_app_thread;
  bool st20p_app_thread_stop;
  bool tx_file_complete; /* for auto_stop: true when whole file has been sent */
};

struct st_app_rx_st20p_session {
  struct st_app_context* ctx;
  int idx;
  st20p_rx_handle handle;
  mtl_handle st;
  int framebuff_cnt;
  int st20p_frame_size;
  int width;
  int height;
  uint8_t num_port;
  uint64_t last_stat_time_ns;
  bool sha_check;

  /* stat */
  int stat_frame_received;
  uint64_t stat_last_time;
  int stat_frame_total_received;
  uint64_t stat_frame_first_rx_time;
  uint64_t stat_frame_last_rx_time; /* for auto_stop: time of last frame received */
  double expect_fps;

  pthread_t st20p_app_thread;
  bool st20p_app_thread_stop;

  char st20p_destination_url[ST_APP_URL_MAX_LEN];
  FILE* st20p_destination_file;
  struct st_display* display;
  uint32_t pcapng_max_pkts;

  bool measure_latency;
  uint64_t stat_latency_us_sum;

  /* for auto_stop feature */
  bool rx_started;             /* true after first frame received */
  int rx_timeout_cnt;          /* consecutive timeout count */
  bool rx_timeout_after_start; /* true when timeout detected after rx_started */

  /* for rx_max_file_size feature */
  uint64_t rx_file_bytes_written;  /* total bytes written to file */
  bool rx_file_size_limit_reached; /* true when file size limit reached */
};

struct st_app_tx_st30p_session {
  struct st_app_context* ctx;

  int idx;
  st30p_tx_handle handle;
  mtl_handle st;
  int framebuff_cnt;
  int st30p_frame_size;
  uint8_t num_port;
  uint64_t last_stat_time_ns;
  /* for now used only with user pacing to keep track of the frame timestamps */
  uint64_t frame_num;
  uint64_t packet_time;
  uint64_t local_tai_base_time;
  struct st_user_time* user_time;

  char st30p_source_url[ST_APP_URL_MAX_LEN];
  uint8_t* st30p_source_begin;
  uint8_t* st30p_source_end;
  uint8_t* st30p_frame_cursor;
  int st30p_source_fd;
  bool st30p_frames_copied;

  double expect_fps;

  pthread_t st30p_app_thread;
  bool st30p_app_thread_stop;
};

struct st_app_rx_st30p_session {
  int idx;
  st30p_rx_handle handle;
  mtl_handle st;
  int framebuff_cnt;
  int st30p_frame_size;

  uint8_t num_port;
  uint64_t last_stat_time_ns;
  char st30p_destination_url[ST_APP_URL_MAX_LEN];
  FILE* st30p_destination_file;

  /* stat */
  int stat_frame_received;
  uint64_t stat_last_time;
  int stat_frame_total_received;
  uint64_t stat_frame_first_rx_time;
  double expect_fps;

  pthread_t st30p_app_thread;
  bool st30p_app_thread_stop;
};

struct st_app_var_params {
  /* force sleep time(us) for sch tasklet sleep */
  uint64_t sch_force_sleep_us;
};

struct st_app_context {
  st_json_context_t* json_ctx;
  struct mtl_init_params para;
  struct st_app_var_params var_para;
  mtl_handle st;
  int test_time_s;
  bool stop;
  bool auto_stop;            /* auto stop after tx file complete and rx timeout */
  uint64_t rx_max_file_size; /* max file size in bytes for rx, 0 means no limit */
  uint8_t tx_dip_addr[MTL_PORT_MAX][MTL_IP_ADDR_LEN]; /* tx destination IP */
  bool has_tx_dst_mac[MTL_PORT_MAX];
  uint8_t tx_dst_mac[MTL_PORT_MAX][MTL_MAC_ADDR_LEN];

  int lcore[ST_APP_MAX_LCORES];
  int rtp_lcore[ST_APP_MAX_LCORES];
  FILE* mtl_log_stream;
  uint64_t last_stat_time_ns;

  bool runtime_session;
  bool enable_hdr_split;
  bool tx_copy_once;
  bool tx_st20p_fused;
  /* the st20p TX sources on the nearest other online node to its port P's node */
  bool tx_st20p_source_sibling_node;
  bool app_bind_lcore;
  bool enable_timing_parser;
  bool enable_timing_parser_meta;
  bool tx_display;
  bool rx_display;
  uint16_t rx_burst_size;
  int force_tx_video_numa;
  int force_rx_video_numa;
  int force_tx_audio_numa;
  int force_rx_audio_numa;

  bool ptp_systime_sync;
  int ptp_sync_cnt;
  int64_t ptp_sync_delta_sum;
  int64_t ptp_sync_delta_max;
  int64_t ptp_sync_delta_min;

  char tx_video_url[ST_APP_URL_MAX_LEN]; /* send video content url*/
  struct st_app_tx_video_session* tx_video_sessions;
  int tx_video_session_cnt;
  int tx_video_rtp_ring_size; /* the ring size for tx video rtp type */
  uint16_t tx_start_vrx;
  uint16_t tx_pad_interval;
  bool tx_static_pad;
  bool tx_exact_user_pacing;
  bool tx_ts_epoch;
  int32_t tx_ts_delta_us;
  enum st21_pacing tx_pacing_type;
  bool tx_no_bulk;
  bool video_sha_check;

  struct st_app_tx_audio_session* tx_audio_sessions;
  char tx_audio_url[ST_APP_URL_MAX_LEN];
  int tx_audio_session_cnt;
  int tx_audio_rtp_ring_size; /* the ring size for tx audio rtp type */
  bool tx_audio_build_pacing;
  bool tx_audio_dedicate_queue;
  int tx_audio_fifo_size;
  int tx_audio_rl_accuracy_us;
  int tx_audio_rl_offset_us;
  enum st30_tx_pacing_way tx_audio_pacing_way;

  struct st_app_tx_anc_session* tx_anc_sessions;
  char tx_anc_url[ST_APP_URL_MAX_LEN];
  int tx_anc_session_cnt;
  int tx_anc_rtp_ring_size; /* the ring size for tx anc rtp type */
  bool tx_anc_dedicate_queue;

  char tx_st22p_url[ST_APP_URL_MAX_LEN]; /* send st22p content url*/
  struct st_app_tx_st22p_session* tx_st22p_sessions;
  int tx_st22p_session_cnt;

  char tx_st40p_url[ST_APP_URL_MAX_LEN];
  struct st_app_tx_st40p_session* tx_st40p_sessions;
  int tx_st40p_session_cnt;

  char tx_st20p_url[ST_APP_URL_MAX_LEN]; /* send st20p content url*/
  struct st_app_tx_st20p_session* tx_st20p_sessions;
  int tx_st20p_session_cnt;

  struct st_app_tx_st30p_session* tx_st30p_sessions;
  int tx_st30p_session_cnt;

  uint8_t rx_ip_addr[MTL_PORT_MAX][MTL_IP_ADDR_LEN];        /* rx IP */
  uint8_t rx_mcast_sip_addr[MTL_PORT_MAX][MTL_IP_ADDR_LEN]; /* rx multicast source IP */

  struct st_app_rx_video_session* rx_video_sessions;
  int rx_video_session_cnt;
  int rx_video_file_frames; /* the frames received saved to file */
  int rx_video_fb_cnt;
  int tx_video_fb_cnt;        /* st20p TX, 0: the default */
  bool rx_pkt_convert;        /* st20p RX: ST20P_RX_FLAG_PKT_CONVERT */
  int rx_video_rtp_ring_size; /* the ring size for rx video rtp type */
  bool has_sdl;               /* has SDL device or not*/
  bool rx_video_multi_thread;
  int rx_audio_dump_time_s; /* the audio dump time */

  struct st_app_rx_audio_session* rx_audio_sessions;
  int rx_audio_session_cnt;
  int rx_audio_rtp_ring_size; /* the ring size for rx audio rtp type */

  struct st_app_rx_anc_session* rx_anc_sessions;
  int rx_anc_session_cnt;

  struct st_app_rx_st22p_session* rx_st22p_sessions;
  int rx_st22p_session_cnt;

  char rx_st20p_url[ST_APP_URL_MAX_LEN]; /* save st20p content url*/
  struct st_app_rx_st20p_session* rx_st20p_sessions;
  int rx_st20p_session_cnt;

  struct st_app_rx_st30p_session* rx_st30p_sessions;
  int rx_st30p_session_cnt;

  struct st_app_rx_st40p_session* rx_st40p_sessions;
  int rx_st40p_session_cnt;

  struct st_app_rx_video_session* rx_st20r_sessions;
  int rx_st20r_session_cnt;

  char tx_st22_url[ST_APP_URL_MAX_LEN]; /* send st22 content url*/
  struct st22_app_tx_session* tx_st22_sessions;
  int tx_st22_session_cnt;
  struct st22_app_rx_session* rx_st22_sessions;
  int rx_st22_session_cnt;
  int st22_bpp;

  uint32_t pcapng_max_pkts;
  char ttf_file[ST_APP_URL_MAX_LEN];
  int utc_offset;

  struct st_user_time user_time;
};

static inline void* st_app_malloc(size_t sz) {
  return malloc(sz);
}

static inline void* st_app_zmalloc(size_t sz) {
  void* p = malloc(sz);
  if (p) memset(p, 0x0, sz);
  return p;
}

static inline void st_app_free(void* p) {
  free(p);
}

static inline uint64_t st_timespec_to_ns(const struct timespec* ts) {
  return ((uint64_t)ts->tv_sec * NS_PER_S) + ts->tv_nsec;
}

static inline void st_ns_to_timespec(uint64_t ns, struct timespec* ts) {
  ts->tv_sec = ns / NS_PER_S;
  ts->tv_nsec = ns % NS_PER_S;
}

/* Monotonic time (in nanoseconds) since some unspecified starting point. */
static inline uint64_t st_app_get_monotonic_time() {
  struct timespec ts;

  clock_gettime(ST_CLOCK_MONOTONIC_ID, &ts);
  return st_timespec_to_ns(&ts);
}

int st_app_video_get_lcore(struct st_app_context* ctx, int sch_idx, bool rtp,
                           unsigned int* lcore);

uint8_t* st_json_ip(struct st_app_context* ctx, st_json_session_base_t* base,
                    enum mtl_session_port port);

int st_set_mtl_log_file(struct st_app_context* ctx, const char* file);

void st_sha_dump(const char* tag, const unsigned char* sha);

uint64_t st_app_user_time(void* ctx, struct st_user_time* user_time, uint64_t frame_num,
                          double frame_time, bool restart_base_time);

int st_app_fmd_ref_open(struct st_app_fmd_ref* ref, const char* url);

void st_app_fmd_ref_close(struct st_app_fmd_ref* ref);

int st_app_fmd_ref_check(struct st_app_fmd_ref* ref, bool in_seq, uint8_t* item,
                         uint16_t padded_size);

#endif
