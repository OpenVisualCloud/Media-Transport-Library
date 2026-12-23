/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 */

#ifndef _MT_LIB_GPU_HEAD_H_
#define _MT_LIB_GPU_HEAD_H_

#include "mt_main.h"
#include "mtl_gpu_api.h"

/* the pixels of one packet that the NIC put in the header mbuf */
struct mt_gpu_scatter_pkt {
  uint8_t data[66];
  uint8_t len;
  /* they start gap bytes before the pixels the NIC wrote to the frame */
  uint8_t gap;
};

/* Moves these pixels to the frames. The CPU does not write them itself: small writes to
 * GPU memory stall the core, and they take the PCIe rate of the NIC. */
struct mt_gpu_scatter;

/* data_offs[k] is the place in the frame of what the NIC writes of packet k */
struct mt_gpu_scatter* mt_gpu_scatter_create(mtl_gpu_handle gpu, void* frames,
                                             size_t frame_stride, size_t frame_size,
                                             uint32_t frames_cnt, uint32_t pkts,
                                             const uint32_t* data_offs);
void mt_gpu_scatter_free(struct mt_gpu_scatter* sc);
/* The host table of a frame, pkts entries, the RX tasklet fills it. */
struct mt_gpu_scatter_pkt* mt_gpu_scatter_pkts(struct mt_gpu_scatter* sc, uint32_t frame);
/* Waits until the GPU has the pixels of the frame, fails if the NIC wrote them somewhere
 * else. Not for a tasklet. */
int mt_gpu_scatter_run(struct mt_gpu_scatter* sc, uint32_t frame);
/* The NIC can write the frame again. */
void mt_gpu_scatter_release(struct mt_gpu_scatter* sc, uint32_t frame);

#endif
