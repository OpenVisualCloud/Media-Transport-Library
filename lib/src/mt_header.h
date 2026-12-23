/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2022 Intel Corporation
 */

#ifndef _MT_LIB_MT_HEAD_H_
#define _MT_LIB_MT_HEAD_H_

#include <stdatomic.h>

enum mt_handle_type {
  MT_HANDLE_UNKNOWN = 0,
  MT_HANDLE_MAIN = 1,

  MT_HANDLE_TX_VIDEO = 8,
  MT_HANDLE_TX_AUDIO = 9,
  MT_HANDLE_TX_ANC = 10,
  MT_HANDLE_RX_VIDEO = 11,
  MT_HANDLE_RX_AUDIO = 12,
  MT_HANDLE_RX_ANC = 13,
  MT_HANDLE_RX_VIDEO_R = 14,
  MT_ST22_HANDLE_TX_VIDEO = 15,
  MT_ST22_HANDLE_RX_VIDEO = 16,
  MT_ST22_HANDLE_PIPELINE_TX = 20,
  MT_ST22_HANDLE_PIPELINE_RX = 21,
  MT_ST22_HANDLE_PIPELINE_ENCODE = 22,
  MT_ST22_HANDLE_PIPELINE_DECODE = 23,
  MT_ST20_HANDLE_PIPELINE_TX = 24,
  MT_ST20_HANDLE_PIPELINE_RX = 25,
  MT_ST20_HANDLE_PIPELINE_CONVERT = 26,
  MT_ST22_HANDLE_DEV_ENCODE = 27,
  MT_ST22_HANDLE_DEV_DECODE = 28,
  MT_ST20_HANDLE_DEV_CONVERT = 29,
  MT_ST30_HANDLE_PIPELINE_TX = 30,
  MT_ST30_HANDLE_PIPELINE_RX = 31,
  MT_ST40_HANDLE_PIPELINE_TX = 32,
  MT_ST40_HANDLE_PIPELINE_RX = 33,

  MT_HANDLE_UDMA = 40,
  MT_HANDLE_UDP = 41,

  MT_HANDLE_MAX,
};

/* total size: 42 */
struct mt_udp_hdr {
  struct rte_ether_hdr eth; /* size: 14 */
  struct rte_ipv4_hdr ipv4; /* size: 20 */
  struct rte_udp_hdr udp;   /* size: 8 */
} __attribute__((__packed__)) __rte_aligned(2);

struct mt_stat_u64 {
  uint64_t max;
  uint64_t min;
  uint64_t cnt;
  uint64_t sum;
};

struct mt_rx_pcap {
  struct mt_pcap* pcap;
  uint32_t dumped_pkts;
  uint32_t dropped_pkts;
  uint32_t required_pkts;
  char file_name[MTL_PCAP_FILE_MAX_LEN];
  bool usdt_dump;
};

/* The slot the tasklets of a scheduler are in, for a writer waiting on a long pass. */
struct mt_sch_dp_slot {
  _Atomic int idx; /* -1 outside every slot */
  bool fence;      /* no membarrier(2): a full fence follows every store of idx */
};

/* frame memory of a hdr split session: the NIC writes the data segment of slot i at
 * frames + i * stride, or with a split_len at frames + (i / mbufs_per_frame) *
 * frame_stride + data_offs[i % mbufs_per_frame] */
struct mt_hdr_split_slots {
  void* frames;
  rte_iova_t frames_iova;
  uint32_t stride;
  uint32_t nb_slots;
  uint32_t mbufs_per_frame;
  /* slot of the last first packet of a frame the session handler saw */
  uint32_t cur_frame_mbuf_idx;
  /* MTL_HDR_SPLIT_ST2110: bytes of each packet the NIC puts in the header mbuf, else 0 */
  uint32_t split_len;
  size_t frame_stride;
  uint32_t* data_offs;
  /* slots the next dequeue leaves out, to bring a packet back to its slot after a loss */
  uint32_t skip;
  /* true while the app or a session slot holds the frame: the NIC must not get its slots
   */
  bool (*frame_busy)(void* priv, uint32_t frame);
  void* frame_busy_priv;
};

#endif
