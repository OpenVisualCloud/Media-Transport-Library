/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 *
 * Harness for the RTCP RX side: mt_rtcp_rx_parse_rtp_packet() tracks the received
 * seqs and mt_rtcp_rx_send_nack_packet() sends the NACK, whose FCIs it reads back.
 */

#ifndef _UT_RTCP_RX_HARNESS_H_
#define _UT_RTCP_RX_HARNESS_H_

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct ut_rrx_ctx ut_rrx_ctx;

struct ut_rrx_fci {
  uint16_t start;
  uint16_t follow;
};

/* mt_rtcp_rx_create() with these mt_rtcp_rx_ops values, NULL if it fails */
ut_rrx_ctx* ut_rrx_create(uint16_t seq_bitmap_size, uint16_t seq_skip_window);
void ut_rrx_destroy(ut_rrx_ctx* ctx);

/* RTP pkts of seq first, first + 1, ... first + n - 1, but those in lost[] */
void ut_rrx_rtp_run(ut_rrx_ctx* ctx, uint16_t first, uint32_t n, const uint16_t* lost,
                    int nb_lost);

/* mt_rtcp_rx_send_nack_packet() now: the FCIs of the NACK it sends, 0 if none */
int ut_rrx_nack(ut_rrx_ctx* ctx, struct ut_rrx_fci* out, int max);

#ifdef __cplusplus
}
#endif

#endif /* _UT_RTCP_RX_HARNESS_H_ */
