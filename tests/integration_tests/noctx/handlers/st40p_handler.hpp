/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2025 Intel Corporation
 */

#pragma once

#include <mtl/st40_pipeline_api.h>

#include <atomic>

#include "pipeline_handler_base.hpp"

class St40pHandler : public PipelineHandlerBase<st40p_tx_ops, st40p_rx_ops,
                                                st40p_tx_handle, st40p_rx_handle> {
 public:
  explicit St40pHandler(st_tests_context* ctx);
  ~St40pHandler() override = default;

  void fillSt40pOps(uint transmissionPort = 31000, uint framebufferQueueSize = 4,
                    uint payloadType = 113, enum st_fps fps = ST_FPS_P60,
                    uint32_t maxUdwSize = 256, uint32_t rtpRingSize = 2048);
  /* ST 2110-41 on both sessions: each frame is one data item of ST40_TEST_FMD_DIT. */
  void enableFastMetadata();

  void startSessionTx() override;
  void startSessionRx() override;

  /* Every frame: one ANC of up to 255 bytes (populateFrame()); strategy; EXPECT
   * put_frame >= 0. */
  void st40pTxDefaultFunction(std::atomic<bool>& stopFlag);
  /* Every frame: ASSERT meta, meta_num > 0 (FMD: meta_num 0, ST40_TEST_FMD_DIT),
   * udw_buff_addr, udw_buffer_fill > 0; strategy; EXPECT put_frame >= 0. */
  void st40pRxDefaultFunction(std::atomic<bool>& stopFlag);

 private:
  void populateFrame(struct st40_frame_info* frame_info, uint32_t frame_idx);
};
