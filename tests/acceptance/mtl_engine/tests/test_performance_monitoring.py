# SPDX-License-Identifier: BSD-3-Clause
# Copyright(c) 2026 Intel Corporation

"""Unit tests of the performance log parsing; they need no host."""

from mtl_engine.performance_monitoring import DUMP_END, DUMP_START, rx_loss


def _dump(second, *lines):
    stamp = f"MTL: 2026-12-23 12:00:{second:02d}, "
    return [
        stamp + f"* *    {DUMP_START}   * *",
        *(stamp + line for line in lines),
        stamp + f"* *    {DUMP_END}   * *",
    ]


LOG = [
    *_dump(
        10,
        "RX_VIDEO_SESSION(1,0): incomplete frames 9, pkts (idx error: 0, unrecovered: 90)",
        "RX_VIDEO_SESSION(1,0): per-port lost pkts 90",
    ),
    *_dump(20, "RX_VIDEO_SESSION(1,0:app_rx_st20p_0): fps 59.9 frames 599 pkts 100"),
    *_dump(
        30,
        "RX_VIDEO_SESSION(1,0): incomplete frames 1, pkts (idx error: 0, unrecovered: 3)",
        "RX_VIDEO_SESSION(1,0): per-port lost pkts 3",
        "RX_VIDEO_SESSION(2,1): incomplete frames 2, pkts (idx error: 0, unrecovered: 4)",
        "RX_VIDEO_SESSION(2,1): per-port lost pkts 4",
        "Error: DEV(1): Status: rx_hw_dropped_packets 5 rx_err_packets 0",
    ),
]


def test_rx_loss_adds_up_the_sessions_of_the_window():
    assert rx_loss(LOG, ["2026-12-23 12:00:20", "2026-12-23 12:00:30"]) == (3, 7, 5)


def test_rx_loss_ignores_the_dumps_outside_the_window():
    assert rx_loss(LOG, ["2026-12-23 12:00:20"]) == (0, 0, 0)
