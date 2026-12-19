/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 *
 * Writes each pattern of tests/common/st41_fmd_patterns.h as one st40_rx_rtp_fuzz input
 * file, fmd_<id>, in the corpus directory: the Ethernet, IPv4, UDP and RTP headers, then
 * the pattern payload. The destination MAC is the multicast 01:00:5e:00:00:01: its bit 0
 * makes st40_rx_rtp_fuzz take the FRAME_LEVEL fast metadata path.
 *
 * Usage: st41_fmd_seeds <corpus directory>
 */

#include <stdio.h>
#include <string.h>

#include "st41_fmd_patterns.h"

#define SEED_HDR_LEN (14 + 20 + 8 + 12)
/* st40_rx_rtp_fuzz ignores a shorter input; zeros past the UDP length fill it up */
#define SEED_MIN_LEN 62

static size_t seed_packet(const struct st41_fmd_pattern* p, uint8_t* pkt, size_t room) {
  static const uint8_t eth[14] = {0x01, 0x00, 0x5e, 0x00, 0x00, 0x01, 0x02,
                                  0x00, 0x00, 0x00, 0x00, 0x01, 0x08, 0x00};
  /* the handler reads only the UDP length, so the IPv4 length and checksum stay 0 */
  static const uint8_t ip[20] = {0x45, 0x00, 0,   0,   0x00, 0x00, 0x40, 0x00, 64, 17,
                                 0,    0,    192, 168, 96,   2,    239,  168,  75, 30};
  int n = st41_fmd_build(p, pkt + SEED_HDR_LEN, room - SEED_HDR_LEN);
  if (n < 0) return 0;
  size_t udp_len = 8 + 12 + (size_t)n;
  uint8_t* l3 = pkt + 14;
  uint8_t* l4 = l3 + 20;
  uint8_t* rtp = l4 + 8;

  memcpy(pkt, eth, sizeof(eth));
  memcpy(l3, ip, sizeof(ip));
  memset(l4, 0, 8);
  l4[0] = l4[2] = 20000 >> 8;
  l4[1] = l4[3] = 20000 & 0xFF;
  l4[4] = (uint8_t)(udp_len >> 8);
  l4[5] = (uint8_t)udp_len;
  memset(rtp, 0, 12);
  rtp[0] = 0x80;
  rtp[1] = 115;
  rtp[3] = 1;
  st41_fmd_put_be32(rtp + 4, 1000);
  st41_fmd_put_be32(rtp + 8, 0x12345678);

  size_t len = SEED_HDR_LEN + (size_t)n;
  return len < SEED_MIN_LEN ? SEED_MIN_LEN : len;
}

int main(int argc, char** argv) {
  size_t num;
  const struct st41_fmd_pattern* t = st41_fmd_patterns(&num);

  if (argc != 2) {
    (void)fprintf(stderr, "Usage: %s <corpus directory>\n", argv[0]);
    return 2;
  }
  for (size_t i = 0; i < num; i++) {
    uint8_t pkt[SEED_HDR_LEN + ST41_FMD_PAYLOAD_MAX];
    char path[4096];

    memset(pkt, 0, sizeof(pkt));
    size_t len = seed_packet(&t[i], pkt, sizeof(pkt));
    if (!len) continue; /* no header can hold the fields */
    int path_len = snprintf(path, sizeof(path), "%s/fmd_%s", argv[1], t[i].id);
    FILE* f = path_len > 0 && (size_t)path_len < sizeof(path) ? fopen(path, "wb") : NULL;
    if (!f) {
      perror(path);
      return 1;
    }
    size_t done = fwrite(pkt, 1, len, f);
    if (fclose(f) || done != len) {
      perror(path);
      return 1;
    }
  }
  return 0;
}
