/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 *
 * The st20p elements with a stubbed session. A picture on the wire is RFC 4175
 * YUV 4:2:2 10 bit, converted by libmtl as the session does it.
 */

#ifndef _GST_ST20P_HARNESS_H_
#define _GST_ST20P_HARNESS_H_

#include <gst/video/video.h>
#include <mtl/mtl_api.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Send one buffer with an mtl_st20p_tx of these caps, take the buffer. Returns the number
 * of pictures that the session got, or -1 if the element refused the caps or the buffer.
 */
int ut_gst_st20p_tx(GstCaps* caps, GstBuffer* buf, uint8_t* wire);

/* The session gives no frame from now on, or gives frames again. */
void ut_gst_st20p_tx_set_no_frame(int no_frame);

/* The session is done with a frame at once, or only after the element has the whole
 * buffer. */
void ut_gst_st20p_tx_set_late_done(int late);

/* The call'th malloc() of the next element fails, 0: none. Returns whether the one asked
 * for before did not come. */
int ut_gst_st20p_tx_fail_malloc(int call);

/* Whether the last call told the streaming thread that the session is ready before it had
 * the frame size. */
int ut_gst_st20p_tx_ready_before_size(void);

/* The session gives no frame from now on, or gives frames again. */
void ut_gst_st20p_rx_set_no_frame(int no_frame);

/* The buffers that the copy path allocated and nobody released. */
int ut_gst_st20p_rx_live_buffers(void);

/* Receive one picture with an mtl_st20p_rx. Returns NULL on failure. */
GstBuffer* ut_gst_st20p_rx(const char* pixel_format, int width, int height,
                           int interlaced, uint8_t* wire);

/* The handle that the elements share, with a stubbed MTL that starts once as DPDK does.
 */
mtl_handle ut_gst_common_init(void);
int ut_gst_common_deinit(mtl_handle handle);
/* MTL is started and not freed. */
int ut_gst_common_runs(void);

#ifdef __cplusplus
}
#endif

#endif
