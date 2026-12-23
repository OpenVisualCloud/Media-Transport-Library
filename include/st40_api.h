/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2022 Intel Corporation
 */

/**
 * @file st40_api.h
 *
 * Interfaces for st2110-40 transport.
 *
 */

#include "st_api.h"

#ifndef _ST40_API_HEAD_H_
#define _ST40_API_HEAD_H_

#if defined(__cplusplus)
extern "C" {
#endif

/**
 * Handle to tx st2110-40(ancillary) session
 */
typedef struct st_tx_ancillary_session_handle_impl* st40_tx_handle;
/**
 * Handle to rx st2110-40(ancillary) session
 */
typedef struct st_rx_ancillary_session_handle_impl* st40_rx_handle;

/**
 * Flag bit in flags of struct st40_tx_ops.
 * P TX destination mac assigned by user
 */
#define ST40_TX_FLAG_USER_P_MAC (MTL_BIT32(0))
/**
 * Flag bit in flags of struct st40_tx_ops.
 * R TX destination mac assigned by user
 */
#define ST40_TX_FLAG_USER_R_MAC (MTL_BIT32(1))
/**
 * Flag bit in flags of struct st40_tx_ops.
 * The app gives the time of each frame in timestamp of struct st40_tx_frame_meta. The lib
 * sends the frame at the start of the epoch nearest that time, up to half a frame time
 * before or after it, or at the time itself with ST40_TX_FLAG_EXACT_USER_PACING. A past
 * time, or one more than 1 s ahead, goes at once; with ST40_TX_FLAG_EXACT_USER_PACING
 * such a time falls back to the default epoch pacing. Only ST10_TIMESTAMP_FMT_TAI is
 * honored; ST10_TIMESTAMP_FMT_MEDIA_CLK is not supported for pacing and falls back to the
 * default epoch-based pacing.
 */
#define ST40_TX_FLAG_USER_PACING (MTL_BIT32(3))
/**
 * Flag bit in flags of struct st40_tx_ops.
 * If enabled, lib assigns the rtp timestamp from st40_tx_frame_meta.timestamp,
 * interpreted per st40_tx_frame_meta.tfmt. ST10_TIMESTAMP_FMT_TAI is used directly.
 * ST10_TIMESTAMP_FMT_MEDIA_CLK is unwrapped against the TAI instant the session's
 * pacing has scheduled for the current frame, to the nearest matching TAI instant,
 * so the supplied ticks must represent a time within about half a 32-bit tick
 * cycle (~6.6 hours at 90kHz) of that instant, or the unwrap resolves to the wrong
 * cycle.
 */
#define ST40_TX_FLAG_USER_TIMESTAMP (MTL_BIT32(4))
/**
 * Flag bit in flags of struct st40_tx_ops.
 * If enable the rtcp.
 * Currently ignored, RTCP is implemented only for st20/st22 video sessions.
 */
#define ST40_TX_FLAG_ENABLE_RTCP (MTL_BIT32(5))
/**
 * Flag bit in flags of struct st40_tx_ops.
 * If use dedicated queue for TX.
 */
#define ST40_TX_FLAG_DEDICATE_QUEUE (MTL_BIT32(6))
/**
 * Flag bit in flags of struct st40_tx_ops.
 * Works together with ST40_TX_FLAG_USER_PACING and makes the sender transmit at the
 * exact timestamp provided by the user instead of aligning to the internal epoch.
 */
#define ST40_TX_FLAG_EXACT_USER_PACING (MTL_BIT32(7))
/**
 * Flag bit in flags of struct st40_tx_ops.
 * Force each RTP packet to carry exactly one ANC packet and allow splitting large
 * ancillary payloads across multiple RTP packets in a frame.
 */
#define ST40_TX_FLAG_SPLIT_ANC_BY_PKT (MTL_BIT32(8))
/**
 * Flag bit in flags of struct st40_tx_ops.
 * The session sends SMPTE ST 2110-41 fast metadata instead of RFC 8331 ANC.
 * payload_type must be 0 (the 115 default) or dynamic, 96-127.
 * For ST40_TYPE_FRAME_LEVEL, st40_frame.data/data_size carry one data item of at
 * most ST40_FMD_MAX_ITEM_BYTES (meta[]/meta_num are ignored), sent as one RTP packet per
 * frame with marker 0, with the Data Item Type and K-bit taken from fmd_dit/fmd_k_bit. A
 * larger item is not sent; the frame is handed back through notify_frame_done. An
 * empty frame (data_size 0) is sent as a zero-item packet, the RTP header alone.
 * ST 2110-41 §5.1 requires a packet at least every 500 ms: without
 * ST40_TX_FLAG_FMD_KEEP_ALIVE, a stream whose app gives no frame for 500 ms does not
 * conform.
 * For ST40_TYPE_RTP_LEVEL, the app builds struct st40_fmd_rtp_hdr packets in
 * network order and the lib sends them as built: it only rewrites the RTP
 * timestamp, with no byte swap and no F-bit handling. The app must build them
 * conformant (marker 0, items word aligned, no Data Item Length of 0) and put at
 * most 4 packets on one RTP timestamp: the lib sends those back to back, and more
 * breaks the ST 2110-41 network compatibility model at frame rates.
 * st40_tx_put_mbuf caps a packet at MTL_PKT_MAX_RTP_BYTES (1352), so an RTP level
 * data item is at most 1336 bytes, not the 1436 of frame level.
 * At the RTP level the app also sends a packet at least every 500 ms (ST 2110-41 §5.1):
 * ST40_TX_FLAG_FMD_KEEP_ALIVE is for the frame level only.
 * Not compatible with ST40_TX_FLAG_SPLIT_ANC_BY_PKT.
 */
#define ST40_TX_FLAG_FAST_METADATA (MTL_BIT32(9))
/**
 * Flag bit in flags of struct st40_tx_ops.
 * Only with ST40_TX_FLAG_FAST_METADATA at ST40_TYPE_FRAME_LEVEL. When no frame packet
 * goes out, the session sends a keep-alive: a zero-item packet (the RTP header alone,
 * marker 0, the next seq, the RTP timestamp of its epoch) at the start of an epoch, less
 * than 400 ms after the last packet. ST 2110-41 asks for a packet at least every 500 ms.
 * A keep-alive does not change the time of a frame, also when the frame waits for a
 * USER_PACING time. stat_fmd_keep_alive of struct st40_tx_user_stats counts the
 * keep-alives.
 */
#define ST40_TX_FLAG_FMD_KEEP_ALIVE (MTL_BIT32(10))

/** Largest fast metadata item: UDP limit 1460 of ST 2110-10 - UDP 8 - RTP 12 - item 4 */
#define ST40_FMD_MAX_ITEM_BYTES (1436)

/**
 * DEBUG / test-only mutation pattern for st40 TX.
 * These modes intentionally craft malformed or edge-case RTP/ANC packets for
 * validation.  The library acts on them **only** when compiled with
 * MTL_SIMULATE_PACKET_DROPS (enabled automatically in debug builds); in release builds
 * the hot-path checks are compiled out and any value set here is silently
 * ignored.
 */
enum st40_tx_test_pattern {
  ST40_TX_TEST_NONE = 0,
  ST40_TX_TEST_NO_MARKER,
  ST40_TX_TEST_SEQ_GAP,
  ST40_TX_TEST_BAD_PARITY,
  ST40_TX_TEST_PACED,
};

/**
 * DEBUG / test-only mutation controls for st40 TX.
 * All fields default to zero/none.  Effective only when the library is built
 * with MTL_SIMULATE_PACKET_DROPS (debug builds); otherwise silently ignored.
 */
struct st40_tx_test_config {
  enum st40_tx_test_pattern pattern; /**< Mutation pattern to apply. */
  uint16_t frame_count;              /**< How many frames to mutate (0 -> apply once). */
  uint16_t paced_pkt_count;          /**< Desired packet count when pattern=PACED. */
  uint32_t paced_gap_ns;             /**< Desired inter-packet spacing when PACED. */
};

/**
 * Flag bit in flags of struct st40_rx_ops, for non MTL_PMD_DPDK_USER.
 * If set, it's application duty to set the rx flow(queue) and multicast join/drop.
 * Use st40_rx_get_queue_meta to get the queue meta(queue number etc) info.
 */
#define ST40_RX_FLAG_DATA_PATH_ONLY (MTL_BIT32(0))
/**
 * Flag bit in flags of struct st40_rx_ops.
 * If enable the rtcp.
 * Currently ignored, RTCP is implemented only for st20/st22 video sessions.
 */
#define ST40_RX_FLAG_ENABLE_RTCP (MTL_BIT32(1))
/**
 * Flag bit in flags of struct st40_rx_ops.
 * If set, skip auto-detection and use the `interlaced` field in st40_rx_ops as-is.
 * Without this flag the library auto-detects progressive vs interlaced from
 * RTP F bits and ignores the initial `interlaced` value once detection completes.
 */
#define ST40_RX_FLAG_DISABLE_AUTO_DETECT (MTL_BIT32(2))
/**
 * Flag bit in flags of struct st40_rx_ops.
 * The session receives SMPTE ST 2110-41 fast metadata (struct st40_fmd_rtp_hdr)
 * instead of RFC 8331 ANC, with no F-bit parsing, interlace detection or F-bit
 * based drop.
 * For ST40_TYPE_RTP_LEVEL, the RTP packet is delivered untouched, in network order.
 * For ST40_TYPE_FRAME_LEVEL, each Data Item Package is delivered as its own frame:
 * the frame holds the Data Item Contents, zero padding included, udw_buffer_fill is
 * the Data Item Length * 4, meta_num is 0 and fmd_dit/fmd_k_bit of
 * struct st40_rx_frame_meta hold the item header. A zero-item packet delivers no
 * frame, and an item larger than framebuff_size is dropped. Each item of a packet
 * takes a free frame at once, so framebuff_cnt must cover the items per packet.
 * status is always ST_FRAME_STATUS_COMPLETE: the item is intact, and seq_discont and
 * seq_lost describe the stream before it. seq_discont is set on the first item
 * delivered after a break: a gap (an RTP seq that skips seqs past the highest seq
 * received, 16-bit wrap aware), a seq restart, a late (out of order) packet, or an item
 * the lib dropped (malformed packet, no free frame, larger than framebuff_size, or
 * refused by notify_frame_ready). seq_lost sums the seqs skipped since the previous
 * delivered item, at most UINT32_MAX; a late packet adds none. A gap that no item
 * reported yet goes on the next item delivered, also on a late one. A duplicate that
 * the ST 2022-7 filter drops is no break. The first packet after create or a source
 * update reports false/0, and so do later items of the same packet unless an item
 * between them was dropped.
 * The ST 2022-7 filter keys on the RTP seq alone, not on the RTP timestamp: it drops
 * a packet whose seq it already accepted, and one more than 63 behind the newest
 * seq. After 20 such old packets in a row, the seq tracking restarts at the seq of
 * the 20th, as for a sender that restarted with a lower seq.
 */
#define ST40_RX_FLAG_FAST_METADATA (MTL_BIT32(3))

/**
 * Session type of st2110-40(ancillary) streaming
 */
enum st40_type {
  ST40_TYPE_FRAME_LEVEL = 0, /**< app interface lib based on frame level */
  ST40_TYPE_RTP_LEVEL,       /**< app interface lib based on RTP level */
  ST40_TYPE_MAX,             /**< max value of this enum */
};

/**
 * A structure describing a st2110-40(ancillary) rfc8331 rtp header
 */
#ifdef MTL_LITTLE_ENDIAN
MTL_PACK(struct st40_rfc8331_rtp_hdr {
  /** Rtp rfc3550 base hdr */
  struct st_rfc3550_rtp_hdr base;
  /** Extended Sequence Number */
  uint16_t seq_number_ext;
  /** Number of octets of the ANC data RTP payload */
  uint16_t length;
  union {
    struct {
      /** reserved */
      uint32_t reserved : 22;
      /** signaling the field specified by the RTP timestamp in an interlaced SDI raster
       */
      uint32_t f : 2;
      /** the count of the total number of ANC data packets carried in the RTP payload */
      uint32_t anc_count : 8;
    } first_hdr_chunk;
    uint32_t swapped_first_hdr_chunk;
  };
});
#else
MTL_PACK(struct st40_rfc8331_rtp_hdr {
  /** Rtp rfc3550 base hdr */
  struct st_rfc3550_rtp_hdr base;
  /** Extended Sequence Number */
  uint16_t seq_number_ext;
  /** Number of octets of the ANC data RTP payload */
  uint16_t length;
  union {
    struct {
      /** the count of the total number of ANC data packets carried in the RTP payload */
      uint32_t anc_count : 8;
      /** signaling the field specified by the RTP timestamp in an interlaced SDI raster
       */
      uint32_t f : 2;
      /** reserved */
      uint32_t reserved : 22;
    } first_hdr_chunk;
    uint32_t swapped_first_hdr_chunk;
  };
});
#endif

/**
 * A structure describing a SMPTE ST 2110-41 (fast metadata) rtp header, used with
 * ST40_TX_FLAG_FAST_METADATA / ST40_RX_FLAG_FAST_METADATA. The data item follows,
 * zero-padded to a 32-bit boundary. On the wire the second word is in network
 * order, convert swapped_fmd_hdr_chunk with htonl/ntohl.
 */
#ifdef MTL_LITTLE_ENDIAN
MTL_PACK(struct st40_fmd_rtp_hdr {
  /** Rtp rfc3550 base hdr */
  struct st_rfc3550_rtp_hdr base;
  union {
    struct {
      /** Data Item Length, in 32-bit words of the padded data item */
      uint32_t data_item_length : 9;
      /** Data Item K-bit */
      uint32_t data_item_k_bit : 1;
      /** Data Item Type */
      uint32_t data_item_type : 22;
    } fmd_hdr_chunk;
    /** Handle to make operating on fmd_hdr_chunk buffer easier */
    uint32_t swapped_fmd_hdr_chunk;
  };
});
#else
MTL_PACK(struct st40_fmd_rtp_hdr {
  /** Rtp rfc3550 base hdr */
  struct st_rfc3550_rtp_hdr base;
  union {
    struct {
      /** Data Item Type */
      uint32_t data_item_type : 22;
      /** Data Item K-bit */
      uint32_t data_item_k_bit : 1;
      /** Data Item Length, in 32-bit words of the padded data item */
      uint32_t data_item_length : 9;
    } fmd_hdr_chunk;
    /** Handle to make operating on fmd_hdr_chunk buffer easier */
    uint32_t swapped_fmd_hdr_chunk;
  };
});
#endif

/* A structure describing the first 32 bits of an ST 2110-40 (ancillary) payload header */
#ifdef MTL_LITTLE_ENDIAN
MTL_PACK(struct st40_rfc8331_payload_hdr_common {
  union {
    struct {
      uint32_t reserved : 22;
      uint32_t f : 2;
      uint32_t anc_count : 8;
    } first_hdr_chunk;
    uint32_t swapped_handle;
  };
});
#else
MTL_PACK(struct st40_rfc8331_payload_hdr_common {
  union {
    struct {
      uint32_t anc_count : 8;
      uint32_t f : 2;
      uint32_t reserved : 22;
    } first_hdr_chunk;
    uint32_t swapped_handle;
  };
});
#endif

/**
 * A structure describing a st2110-40(ancillary) rfc8331 payload header
 */
#ifdef MTL_LITTLE_ENDIAN
MTL_PACK(struct st40_rfc8331_payload_hdr {
  union {
    struct {
      /** the source data stream number of the ANC data packet */
      uint32_t stream_num : 7;
      /** whether the data stream number of a multi-stream data mapping */
      uint32_t s : 1;
      /** the location of the ANC data packet in the SDI raster */
      uint32_t horizontal_offset : 12;
      /** line number corresponds to the location (vertical) of the ANC data packet */
      uint32_t line_number : 11;
      /** the ANC data uses luma (Y) data channel */
      uint32_t c : 1;
    } first_hdr_chunk;
    /** Handle to make operating on first_hdr_chunk buffer easier */
    uint32_t swapped_first_hdr_chunk;
  };
  union {
    struct {
      /** Starting point of the UDW (user data words) */
      uint32_t rsvd_for_udw : 2;
      /** Data Count */
      uint32_t data_count : 10;
      /** Secondary Data Identification Word */
      uint32_t sdid : 10;
      /** Data Identification Word */
      uint32_t did : 10;
    } second_hdr_chunk;
    /** Handle to make operating on second_hdr_chunk buffer easier */
    uint32_t swapped_second_hdr_chunk;
  };
});
#else
MTL_PACK(struct st40_rfc8331_payload_hdr {
  union {
    struct {
      /** the ANC data uses luma (Y) data channel */
      uint32_t c : 1;
      /** line number corresponds to the location (vertical) of the ANC data packet */
      uint32_t line_number : 11;
      /** the location of the ANC data packet in the SDI raster */
      uint32_t horizontal_offset : 12;
      /** whether the data stream number of a multi-stream data mapping */
      uint32_t s : 1;
      /** the source data stream number of the ANC data packet */
      uint32_t stream_num : 7;
    } first_hdr_chunk;
    /** Handle to make operating on first_hdr_chunk buffer easier */
    uint32_t swapped_first_hdr_chunk;
  };
  union {
    struct {
      /** Data Identification Word */
      uint32_t did : 10;
      /** Secondary Data Identification Word */
      uint32_t sdid : 10;
      /** Data Count */
      uint32_t data_count : 10;
      /** Starting point of the UDW (user data words) */
      uint32_t rsvd_for_udw : 2;
    } second_hdr_chunk;
    /** Handle to make operating on second_hdr_chunk buffer easier */
    uint32_t swapped_second_hdr_chunk;
  };
});
#endif

/**
 * Structure for ST2110-40(ancillary) meta
 */
struct st40_meta {
  /** the ANC data uses luma (Y) data channel */
  uint16_t c;
  /** line number corresponds to the location (vertical) of the ANC data packet */
  uint16_t line_number;
  /** the location of the ANC data packet in the SDI raster */
  uint16_t hori_offset;
  /** whether the data stream number of a multi-stream data mapping */
  uint16_t s;
  /** the source data stream number of the ANC data packet */
  uint16_t stream_num;
  /** Data Identification Word */
  uint16_t did;
  /** Secondary Data Identification Word */
  uint16_t sdid;
  /** Size of the User Data Words  */
  uint16_t udw_size;
  /** Offset of the User Data Words  */
  uint16_t udw_offset;
};

/**
 * Max number of meta in one ST2110-40(ancillary) frame
 */
#define ST40_MAX_META (20)

/**
 * Structure for ST2110-40(ancillary) frame
 */
struct st40_frame {
  struct st40_meta meta[ST40_MAX_META]; /**<  Meta data  */
  uint8_t* data;                        /**<  Handle to data buffer  */
  uint32_t data_size;                   /**<  Size of content data  */
  uint32_t meta_num;                    /**<  number of meta data  */
};

/**
 * Frame meta data of st2110-40(ancillary) tx streaming
 */
struct st40_tx_frame_meta {
  /** Frame fps */
  enum st_fps fps;
  /**
   * Frame timestamp format. When ST40_TX_FLAG_USER_PACING is set, only
   * ST10_TIMESTAMP_FMT_TAI is honored for pacing; ST10_TIMESTAMP_FMT_MEDIA_CLK
   * falls back to the default epoch-based pacing.
   */
  enum st10_timestamp_fmt tfmt;
  /** Frame timestamp value */
  uint64_t timestamp;
  /** epoch */
  uint64_t epoch;
  /** Second field type indicate for interlaced mode, set by user */
  bool second_field;
  /** Timestamp value in the rtp header */
  uint32_t rtp_timestamp;
};

/**
 * The structure describing how to create a tx st2110-40(ancillary) session.
 * Include the PCIE port and other required info.
 */
struct st40_tx_ops {
  /** Mandatory. destination IP address */
  uint8_t dip_addr[MTL_SESSION_PORT_MAX][MTL_IP_ADDR_LEN];
  /** Mandatory. Pcie BDF path like 0000:af:00.0, should align to BDF of mtl_init */
  char port[MTL_SESSION_PORT_MAX][MTL_PORT_MAX_LEN];
  /** Mandatory. 1 or 2, num of ports this session attached to */
  uint8_t num_port;
  /** Mandatory. UDP destination port number */
  uint16_t udp_port[MTL_SESSION_PORT_MAX];

  /** Mandatory. Session streaming type, frame or RTP */
  enum st40_type type;
  /** Mandatory. Session fps */
  enum st_fps fps;
  /** Mandatory. 7 bits payload type define in RFC3550 */
  uint8_t payload_type;
  /** Mandatory. interlaced or not */
  bool interlaced;

  /** Optional. Synchronization source defined in RFC3550, if zero the session will assign
   * a random value */
  uint32_t ssrc;
  /** Optional. name */
  const char* name;
  /** Optional. private data to the callback function */
  void* priv;
  /** Optional. see ST40_TX_FLAG_* for possible flags */
  uint32_t flags;

  /** Optional. DEBUG / test-only mutation config (see struct st40_tx_test_config).
   *  Effective only in debug builds (MTL_SIMULATE_PACKET_DROPS); silently ignored
   * otherwise. */
  struct st40_tx_test_config test;

  /**
   * Mandatory for ST40_TYPE_FRAME_LEVEL.
   * the frame buffer count requested for one st40 tx session,
   */
  uint16_t framebuff_cnt;
  /**
   * Mandatory for ST40_TYPE_FRAME_LEVEL. callback when lib require a new frame for
   * sending. User should provide the next available frame index to next_frame_idx. It
   * implicit means the frame ownership will be transferred to lib, And only non-block
   * method can be used in this callback as it run from lcore tasklet routine.
   */
  int (*get_next_frame)(void* priv, uint16_t* next_frame_idx,
                        struct st40_tx_frame_meta* meta);
  /**
   * Optional for ST40_TYPE_FRAME_LEVEL. callback when lib finish sending one frame.
   * frame_idx indicate the frame which finish the transmit.
   * It implicit means the frame ownership is transferred to app.
   * And only non-block method can be used in this callback as it run from lcore tasklet
   * routine.
   */
  int (*notify_frame_done)(void* priv, uint16_t frame_idx,
                           struct st40_tx_frame_meta* meta);

  int (*notify_frame_late)(void* priv, uint64_t epoch_skipped);

  /** Optional. UDP source port number, leave as 0 to use same port as dst */
  uint16_t udp_src_port[MTL_SESSION_PORT_MAX];
  /**
   * Optional. tx destination mac address.
   * Valid if ST40_TX_FLAG_USER_P(R)_MAC is enabled
   */
  uint8_t tx_dst_mac[MTL_SESSION_PORT_MAX][MTL_MAC_ADDR_LEN];

  /** Mandatory for ST40_TYPE_RTP_LEVEL. rtp ring queue size, must be power of 2 */
  uint32_t rtp_ring_size;
  /**
   * Mandatory for ST40_TYPE_RTP_LEVEL. callback when lib finish the sending of one rtp
   * packet, And only non-block method can be used in this callback as it run from lcore
   * tasklet routine.
   */
  int (*notify_rtp_done)(void* priv);

  /**
   * Optional, only with ST40_TX_FLAG_FAST_METADATA. 22-bit Data Item Type, the
   * reserved 0x300000-0x3FEFFF is rejected.
   */
  uint32_t fmd_dit;
  /** Optional, only with ST40_TX_FLAG_FAST_METADATA. Data Item K-bit, 0 or 1 */
  uint8_t fmd_k_bit;
};

/**
 * Frame meta data of st2110-40(ancillary) rx streaming.
 *
 * Mirrors `struct st30_rx_frame_meta` so a future merge of ST30/ST40 RX
 * transport code is straightforward.  Filled by the transport assembler
 * before invoking `notify_frame_ready`.
 */
struct st40_rx_frame_meta {
  /** Frame timestamp format */
  enum st10_timestamp_fmt tfmt;
  /** Frame timestamp value (media clock) */
  uint64_t timestamp;
  /** TAI timestamp captured for the first received RTP packet of this frame */
  uint64_t timestamp_first_pkt;
  /** Timestamp value in the RTP header */
  uint32_t rtp_timestamp;

  /** Total RTP packets used to assemble this frame (excludes redundant duplicates) */
  uint32_t pkts_total;
  /** Per-session-port RTP packets received for this frame */
  uint32_t pkts_recv[MTL_SESSION_PORT_MAX];

  /** Per-session-port intra-frame seq gaps (after the per-port redundancy filter) */
  uint32_t port_seq_lost[MTL_SESSION_PORT_MAX];
  /** Per-session-port intra-frame seq discontinuity flag */
  bool port_seq_discont[MTL_SESSION_PORT_MAX];

  /** Session-level intra-frame seq gaps after redundancy bitmap correction. With
   * ST40_RX_FLAG_FAST_METADATA: the RTP seqs skipped past the highest seq received
   * since the previous data item; a late packet adds none. */
  uint32_t seq_lost;
  /** Session-level intra-frame seq discontinuity flag. With
   * ST40_RX_FLAG_FAST_METADATA: a gap, a seq restart or a dropped item before this
   * data item, or a late (out of order) item. */
  bool seq_discont;

  /** True when an RTP marker bit was observed on any packet in this frame */
  bool rtp_marker;
  /** True if the RTP F bits identified this frame as interlaced */
  bool interlaced;
  /** True when the frame is the second field of an interlaced pair (F=0b11) */
  bool second_field;

  /** Number of `struct st40_meta` entries written into the meta array */
  uint32_t meta_num;
  /** Pointer to the meta array, sized ST40_MAX_META, owned by transport */
  struct st40_meta* meta;
  /** Bytes written into the UDW buffer */
  size_t udw_buffer_fill;

  /** Frame status (complete / corrupted) */
  enum st_frame_status status;

  /** Only with ST40_RX_FLAG_FAST_METADATA. Data Item Type of the delivered item */
  uint32_t fmd_dit;
  /** Only with ST40_RX_FLAG_FAST_METADATA. Data Item K-bit of the delivered item */
  uint8_t fmd_k_bit;
};

/**
 * The structure describing how to create a rx st2110-40(ancillary) session.
 * Include the PCIE port and other required info
 */
struct st40_rx_ops {
  union {
    /** Mandatory. multicast IP address or sender IP for unicast */
    uint8_t ip_addr[MTL_SESSION_PORT_MAX][MTL_IP_ADDR_LEN];
    /** deprecated, use ip_addr instead, sip_addr is confusing */
    uint8_t sip_addr[MTL_SESSION_PORT_MAX][MTL_IP_ADDR_LEN] __mtl_deprecated_msg(
        "Use ip_addr instead");
  };
  /** Mandatory. 1 or 2, num of ports this session attached to */
  uint8_t num_port;
  /** Mandatory. Pcie BDF path like 0000:af:00.0, should align to BDF of mtl_init */
  char port[MTL_SESSION_PORT_MAX][MTL_PORT_MAX_LEN];
  /** Mandatory. UDP dest port number */
  uint16_t udp_port[MTL_SESSION_PORT_MAX];

  /** Mandatory. Session streaming type, frame or RTP. */
  enum st40_type type;

  /** Mandatory. 7 bits payload type define in RFC3550. Zero means disable the
   * payload_type check on the RX pkt path */
  uint8_t payload_type;
  /** Optional. interlaced or not. When ST40_RX_FLAG_DISABLE_AUTO_DETECT is set,
   * this value is used as-is. Otherwise it serves as the initial value
   * before auto-detection from RTP F bits overrides it. */
  bool interlaced;

  /** Optional. source filter IP address of multicast */
  uint8_t mcast_sip_addr[MTL_SESSION_PORT_MAX][MTL_IP_ADDR_LEN];
  /** Optional. Synchronization source defined in RFC3550, RX session will check the
   * incoming RTP packets match the ssrc. Leave to zero to disable the ssrc check */
  uint32_t ssrc;
  /** Optional. name */
  const char* name;
  /** Optional. private data to the callback function */
  void* priv;
  /** Optional. see ST40_RX_FLAG_* for possible flags */
  uint32_t flags;

  /** Mandatory for ST40_TYPE_RTP_LEVEL. rtp ring queue size, must be power of 2 */
  uint32_t rtp_ring_size;
  /**
   * Mandatory for ST40_TYPE_RTP_LEVEL. The callback when lib receive one rtp packet.
   * And only non-block method can be used in this callback as it run from lcore tasklet
   * routine.
   */
  int (*notify_rtp_ready)(void* priv);

  /**
   * Mandatory for ST40_TYPE_FRAME_LEVEL.  Number of frame buffers in the
   * transport-owned pool.
   */
  uint16_t framebuff_cnt;
  /**
   * Mandatory for ST40_TYPE_FRAME_LEVEL.  Size in bytes of the User Data Word
   * buffer attached to each frame slot.  Sized by the consumer to fit the
   * largest expected ANC payload.
   */
  uint32_t framebuff_size;
  /**
   * Mandatory for ST40_TYPE_FRAME_LEVEL.  Callback when lib finishes assembling
   * one full frame.  Frame ownership is transferred to the app; the app must
   * call `st40_rx_put_framebuff` once it has consumed the frame.
   * frame: pointer to the UDW buffer of the frame.
   * meta:  transport-filled meta (timestamps, packet counts, seq stats, etc).
   * return:
   *   - 0:  app accepted the frame.
   *   - <0: lib will reclaim the frame slot immediately.
   * Must be non-blocking — runs on the lcore tasklet.
   */
  int (*notify_frame_ready)(void* priv, void* frame, struct st40_rx_frame_meta* meta);
};

/**
 * A structure used to retrieve general statistics(I/O) for a st40 tx session.
 */
struct st40_tx_user_stats {
  struct st_tx_user_stats common;
  uint64_t stat_interlace_first_field;
  uint64_t stat_interlace_second_field;
  /** zero-item packets that ST40_TX_FLAG_FMD_KEEP_ALIVE sent */
  uint64_t stat_fmd_keep_alive;
};

/**
 * A structure used to retrieve general statistics(I/O) for a st40 rx session.
 */
struct st40_rx_user_stats {
  struct st_rx_user_stats common;
  uint64_t stat_pkts_dropped;
  uint64_t stat_pkts_enqueue_fail;
  uint64_t stat_interlace_first_field;
  uint64_t stat_interlace_second_field;
  uint64_t stat_pkts_wrong_interlace_dropped;
  /**
   * Fast metadata packets that break a "shall" of SMPTE ST 2110-41 §5.2, RTP marker 1
   * or a payload type below 96 when ops payload_type is 0, or that hold an item with a
   * reserved Data Item Type (§8.5), 0x300000-0x3FEFFF. The lib still delivers the
   * packet and its items.
   */
  uint64_t stat_pkts_fmd_sender_fault;
  /**
   * Fast metadata, ST40_TYPE_FRAME_LEVEL: packets whose CSRC list, header extension or
   * RTP padding overruns the RTP packet, or that hold a malformed item: a Data Item
   * Length of 0, an item past the payload end, or 1-3 bytes after the last item. The
   * items before the fault are delivered, the rest of the packet is not.
   */
  uint64_t stat_pkts_fmd_parse_err;
  /**
   * Fast metadata, ST40_TYPE_FRAME_LEVEL: items the lib dropped, for no free frame or
   * for a size larger than framebuff_size.
   */
  uint64_t stat_fmd_items_dropped;
};

/**
 * Retrieve the general statistics(I/O) for one tx st2110-40(ancillary) session.
 *
 * @note Thread-safe. Briefly acquires the per-session spinlock. Do not call it from
 * this session's callbacks: they may run with that spinlock held, so it deadlocks.
 * @param handle
 *   The handle to the tx st2110-40(ancillary) session.
 * @param stats
 *   A pointer to stats structure.
 * @return
 *   - >=0 succ.
 *   - <0: Error code.
 */
int st40_tx_get_session_stats(st40_tx_handle handle, struct st40_tx_user_stats* stats);

/**
 * Reset the general statistics(I/O) for one tx st2110-40(ancillary) session.
 *
 * @note Thread-safe. Briefly acquires the per-session spinlock. Do not call it from
 * this session's callbacks: they may run with that spinlock held, so it deadlocks.
 * @param handle
 *   The handle to the tx st2110-40(ancillary) session.
 * @return
 *   - >=0 succ.
 *   - <0: Error code.
 */
int st40_tx_reset_session_stats(st40_tx_handle handle);

/**
 * Create one tx st2110-40(ancillary) session.
 *
 * @param mt
 *   The handle to the media transport device context.
 * @param ops
 *   The pointer to the structure describing how to create a tx st2110-40(ancillary)
 * session.
 * @return
 *   - NULL on error.
 *   - Otherwise, the handle to the tx st2110-40(ancillary) session.
 */
st40_tx_handle st40_tx_create(mtl_handle mt, struct st40_tx_ops* ops);

/**
 * Free the tx st2110-40(ancillary) session.
 *
 * @param handle
 *   The handle to the tx st2110-40(ancillary) session.
 * @return
 *   - 0: Success, tx st2110-40(ancillary) session freed.
 *   - <0: Error code of the tx st2110-40(ancillary) session free.
 */
int st40_tx_free(st40_tx_handle handle);

/**
 * Online update the destination info for the tx st2110-40(ancillary) session.
 * The RTP seq goes on from the old destination.
 *
 * @param handle
 *   The handle to the tx st2110-40(ancillary) session.
 * @param dst
 *   The pointer to the tx st2110-40(ancillary) destination info.
 * @return
 *   - 0: Success, tx st2110-40(ancillary) session destination update succ.
 *   - <0: Error code of the rx st2110-40(ancillary) session destination update.
 */
int st40_tx_update_destination(st40_tx_handle handle, struct st_tx_dest_info* dst);

/**
 * Get the framebuffer pointer from the tx st2110-40(ancillary) session.
 * For ST40_TYPE_FRAME_LEVEL.
 *
 * @param handle
 *   The handle to the tx st2110-40(ancillary) session.
 * @param idx
 *   The framebuffer index, should be in range [0, framebuff_cnt of st40_tx_ops].
 * @return
 *   - NULL on error.
 *   - Otherwise, the framebuffer pointer.
 */
void* st40_tx_get_framebuffer(st40_tx_handle handle, uint16_t idx);

/**
 * Retrieve the general statistics(I/O) for one rx st2110-40(ancillary) session.
 *
 * @note Thread-safe. Briefly acquires the per-session spinlock. Do not call it from
 * this session's callbacks: they may run with that spinlock held, so it deadlocks.
 * @param handle
 *   The handle to the rx st2110-40(ancillary) session.
 * @param stats
 *   A pointer to stats structure.
 * @return
 *   - >=0 succ.
 *   - <0: Error code.
 */
int st40_rx_get_session_stats(st40_rx_handle handle, struct st40_rx_user_stats* stats);

/**
 * Reset the general statistics(I/O) for one rx st2110-40(ancillary) session.
 *
 * @note Thread-safe. Briefly acquires the per-session spinlock. Do not call it from
 * this session's callbacks: they may run with that spinlock held, so it deadlocks.
 * @param handle
 *   The handle to the rx st2110-40(ancillary) session.
 * @return
 *   - >=0 succ.
 *   - <0: Error code.
 */
int st40_rx_reset_session_stats(st40_rx_handle handle);

/**
 * Get the mbuf pointer and usrptr of the mbuf from the tx st2110-40(ancillary) session.
 * For ST40_TYPE_RTP_LEVEL.
 * Must call st40_tx_put_mbuf to return the mbuf after rtp pack done.
 *
 * @param handle
 *   The handle to the tx st2110-40(ancillary) session.
 * @param usrptr
 *   *usrptr will be point to the user data(rtp) area inside the mbuf.
 * @return
 *   - NULL if no available mbuf in the ring.
 *   - Otherwise, the dpdk mbuf pointer.
 */
void* st40_tx_get_mbuf(st40_tx_handle handle, void** usrptr);

/**
 * Put back the mbuf which get by st40_tx_get_mbuf to the tx st2110-40(ancillary) session.
 * For ST40_TYPE_RTP_LEVEL.
 *
 * @param handle
 *   The handle to the tx st2110-40(ancillary) session.
 * @param mbuf
 *   the dpdk mbuf pointer by st40_tx_get_mbuf.
 * @param len
 *   the rtp package length, include both header and payload.
 * @return
 *   - 0 if successful.
 *   - <0: Error code if put fail.
 */
int st40_tx_put_mbuf(st40_tx_handle handle, void* mbuf, uint16_t len);

/**
 * Create one rx st2110-40(ancillary) session.
 *
 * @param mt
 *   The handle to the media transport device context.
 * @param ops
 *   The pointer to the structure describing how to create a rx
 * st2110-40(ancillary) session.
 * @return
 *   - NULL on error.
 *   - Otherwise, the handle to the rx st2110-40(ancillary) session.
 */
st40_rx_handle st40_rx_create(mtl_handle mt, struct st40_rx_ops* ops);

/**
 * Online update the source info for the rx st2110-40(ancillary) session.
 *
 * @param handle
 *   The handle to the rx st2110-40(ancillary) session.
 * @param src
 *   The pointer to the rx st2110-40(ancillary) source info.
 * @return
 *   - 0: Success, rx st2110-40(ancillary) session source update succ.
 *   - <0: Error code of the rx st2110-40(ancillary) session source update.
 */
int st40_rx_update_source(st40_rx_handle handle, struct st_rx_source_info* src);

/**
 * Free the rx st2110-40(ancillary) session.
 *
 * @param handle
 *   The handle to the rx st2110-40(ancillary) session.
 * @return
 *   - 0: Success, rx st2110-40(ancillary) session freed.
 *   - <0: Error code of the rx st2110-40(ancillary) session free.
 */
int st40_rx_free(st40_rx_handle handle);

/**
 * Get the mbuf pointer and usrptr of the mbuf from the rx st2110-40(ancillary) session.
 * For ST40_TYPE_RTP_LEVEL.
 * Must call st40_rx_put_mbuf to return the mbuf after consume it.
 *
 * @param handle
 *   The handle to the tx st2110-40(ancillary) session.
 * @param usrptr
 *   *usrptr will be point to the user data(rtp) area inside the mbuf.
 * @param len
 *   The length of the rtp packet, include both the header and payload, taken from the
 *   UDP header so any Ethernet padding is left out.
 * @return
 *   - NULL if no available mbuf in the ring.
 *   - Otherwise, the dpdk mbuf pointer.
 */
void* st40_rx_get_mbuf(st40_rx_handle handle, void** usrptr, uint16_t* len);

/**
 * Put back the mbuf which get by st40_rx_get_mbuf to the rx st2110-40(ancillary) session.
 * For ST40_TYPE_RTP_LEVEL.
 *
 * @param handle
 *   The handle to the rx st2110-40(ancillary) session.
 * @param mbuf
 *   the dpdk mbuf pointer by st40_rx_get_mbuf.
 */
void st40_rx_put_mbuf(st40_rx_handle handle, void* mbuf);

/**
 * Return a frame buffer obtained via the `notify_frame_ready` callback to the
 * rx st2110-40(ancillary) session.  For ST40_TYPE_FRAME_LEVEL.
 *
 * @param handle
 *   The handle to the rx st2110-40(ancillary) session.
 * @param frame
 *   The UDW buffer pointer that was passed to `notify_frame_ready`.
 * @return
 *   - 0:  Success.
 *   - <0: Error code.
 */
int st40_rx_put_framebuff(st40_rx_handle handle, void* frame);

/**
 * Get the queue meta attached to rx st2110-40(ancillary) session.
 *
 * @param handle
 *   The handle to the rx st2110-40(ancillary) session.
 * @param meta
 *   the rx queue meta info.
 * @return
 *   - 0: Success.
 *   - <0: Error code.
 */
int st40_rx_get_queue_meta(st40_rx_handle handle, struct st_queue_meta* meta);

/**
 * Get udw from from st2110-40(ancillary) payload.
 *
 * @param idx
 *   Index.
 * @param data
 *   The pointer to st2110-40 payload.
 * @return
 *   - udw
 */
uint16_t st40_get_udw(uint32_t idx, const uint8_t* data);

/**
 * Set udw from for st2110-40(ancillary) payload.
 *
 * @param idx
 *   Index.
 * @param udw
 *   udw value to set.
 * @param data
 *   The pointer to st2110-40 payload.
 */
void st40_set_udw(uint32_t idx, uint16_t udw, uint8_t* data);

/**
 * Calculate checksum from st2110-40(ancillary) payload.
 *
 * @param data_num
 *   Index.
 * @param data
 *   The pointer to st2110-40 payload.
 * @return
 *   - checksum
 */
uint16_t st40_calc_checksum(uint32_t data_num, const uint8_t* data);

/**
 * Wire-aligned byte size of one RFC 8331 ANC data packet inside an RTP
 * payload (4-byte payload header + 10-bit-packed DID/SDID/DC/UDW[]/checksum,
 * ceil to whole bytes, then rounded up to a 4-byte boundary).
 *
 * @param udw_size
 *   User Data Word count (0..255, the 8-bit DataCount field).
 * @return byte count to advance per ANC packet on the wire.
 */
uint32_t st40_rfc8331_payload_bytes(uint16_t udw_size);

/**
 * Byte-swap the first header chunk of an RFC 8331 RTP header in place
 * between host and network order.
 */
void st40_rfc8331_rtp_hdr_bswap(struct st40_rfc8331_rtp_hdr* hdr);

/**
 * Byte-swap both header chunks of an RFC 8331 payload header in place
 * between host and network order.
 */
void st40_rfc8331_payload_hdr_bswap(struct st40_rfc8331_payload_hdr* hdr);

/**
 * Result of st40_rfc8331_decode_packet().
 */
enum st40_rfc8331_decode_result {
  ST40_RFC8331_DECODE_OK = 0,
  ST40_RFC8331_DECODE_SHORT_BUFFER,
  ST40_RFC8331_DECODE_PARITY_FAIL,
  ST40_RFC8331_DECODE_CHECKSUM_FAIL,
};

/**
 * Decode one wire-order RFC 8331 ANC sub-packet from @p buf (capacity
 * @p room), write parsed meta to @p meta and up to @p udw_cap stripped
 * UDW bytes (low 8 bits per word) to @p udw_out.
 *
 * On success @p *consumed is set to the number of bytes occupied on the
 * wire (post 4-byte alignment) so the caller can advance to the next
 * sub-packet. @p udw_out may be NULL with @p udw_cap == 0 when the
 * caller only needs meta and size.
 */
enum st40_rfc8331_decode_result st40_rfc8331_decode_packet(
    const uint8_t* buf, uint32_t room, struct st40_meta* meta, uint8_t* udw_out,
    uint32_t udw_cap, uint32_t* consumed);

/**
 * Encode one ANC sub-packet at @p buf (capacity @p room) from @p meta and
 * @p udw_in (meta->udw_size bytes; may be NULL when meta->udw_size == 0).
 * On success writes wire-order bytes and sets @p *written to the bytes
 * occupied on the wire.
 *
 * Used by in-tree TX (st_tx_ancillary_session.c) as well as external
 * callers/plugins.
 *
 * @return
 *   - 0 on success
 *   - -ENOSPC if @p room is too small for the packet
 *   - -EINVAL if @p meta->udw_size exceeds the wire field's 8-bit range (255)
 */
int st40_rfc8331_encode_packet(uint8_t* buf, uint32_t room, const struct st40_meta* meta,
                               const uint8_t* udw_in, uint32_t* written);

/**
 * Add parity from st2110-40(ancillary) payload.
 *
 * @param val
 *   value.
 * @return
 *   - parity
 */
uint16_t st40_add_parity_bits(uint16_t val);

/**
 * Check parity for st2110-40(ancillary) payload.
 *
 * @param val
 *   value.
 * @return
 *   - 0: Success.
 *   - <0: Error code.
 */
int st40_check_parity_bits(uint16_t val);

#if defined(__cplusplus)
}
#endif

#endif
