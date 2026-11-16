# SPDX-License-Identifier: BSD-3-Clause
# Copyright(c) 2026 Intel Corporation

"""The load of a perf-compare instance: the wire rate of its streams, and its sessions on
each port."""

from __future__ import annotations

import math

# The link of each port of the perf pair; the refs job of perf-compare.yml fills its
# ports by it too.
PORT_BPS = 100e9


class Load:
    """The wire rate of a stream, and the sessions of an instance on each of its ports."""

    @staticmethod
    def stream_bps(width: int, height: int, fps: float) -> float:
        """The wire rate of a 4:2:2 10-bit stream: 20 bits a pixel, paced over 1125 of
        1080 lines, in MTL's packets of 1320 bytes of pixels that take 1406 on the
        wire."""
        return width * height * 20 * fps * 1125 / 1080 * 1406 / 1320

    @staticmethod
    def codestream_packets(width: int, height: int) -> int:
        """The packets of an st22p frame as RxTxApp codes it: 3 bits a pixel
        (tx_st22p_app.c) and MTL's 60 bytes of JPEG XS boxes, in packets of 1280 bytes
        of codestream: 608 at 1080p."""
        return math.ceil((width * height * 3 // 8 + 60) / 1280)

    @staticmethod
    def codestream_bps(width: int, height: int, fps: float) -> float:
        """The wire rate of an st22p stream: Load.codestream_packets() a frame, which
        take 1362 bytes on the wire each, paced over 1125 of 1080 lines."""
        return Load.codestream_packets(width, height) * 1362 * 8 * fps * 1125 / 1080

    @staticmethod
    def port_sessions(sessions: int, ports: int, bps: float) -> list[int]:
        """The *sessions* of an instance on each of its *ports*, each port but the last
        filled with as many streams of *bps* as 100 Gb/s carry before the next: 37 x
        1080p59 on two ports are 36 and 1, and 20 are 20 and 0. The last port takes the
        rest, which its link may not carry."""
        most = int(PORT_BPS // bps)
        shares = []
        for _ in range(ports - 1):
            shares.append(min(sessions, most))
            sessions -= shares[-1]
        return shares + [sessions]
