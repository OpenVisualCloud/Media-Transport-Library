/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 *
 * What a test does while st20p_rx_free() or st22p_rx_free() runs on a session with a
 * codec plugin. Each hook gets arg.
 */

#ifndef TESTS_UNIT_PIPELINE_RX_FREE_HOOKS_H
#define TESTS_UNIT_PIPELINE_RX_FREE_HOOKS_H

struct ut_rx_free_hooks {
  void (*notify)(void* arg);         /* notify_frame_available of the plugin */
  void (*plugin_free)(void* arg);    /* free_session of the plugin */
  void (*transport_free)(void* arg); /* the free of the transport */
  void* arg;
};

#endif /* TESTS_UNIT_PIPELINE_RX_FREE_HOOKS_H */
