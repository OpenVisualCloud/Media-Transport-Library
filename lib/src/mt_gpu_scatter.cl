/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 *
 * The kernel of mt_gpu_scatter_run(), one work-item for each packet: puts the pixels that
 * the NIC left in the header mbuf in front of the pixels it wrote to the frame.
 * mt_gpu_scatter_spv.h holds it as SPIR-V, make that file again after a change here.
 */

/* struct mt_gpu_scatter_pkt */
struct pkt {
  uchar data[66];
  uchar len;
  uchar gap;
};

kernel void scatter(global uchar* frame, global const struct pkt* pkts,
                    global const uint* data_offs) {
  size_t k = get_global_id(0);
  global const struct pkt* p = &pkts[k];
  global uchar* dst = frame + data_offs[k] - p->gap;
  uint len = p->len;

  for (uint i = 0; i < len; i++) dst[i] = p->data[i];
}
