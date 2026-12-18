# SPDX-License-Identifier: BSD-3-Clause
# Copyright 2026 Intel Corporation
# nmos-testing UserConfig for the mtl_nmos tests (mounted as nmostesting/UserConfig.py).
# Static registry, no DNS-SD (no mDNS on the internal docker network), default timeouts.
from . import Config as CONFIG

CONFIG.ENABLE_DNS_SD = False
CONFIG.QUERY_API_HOST = "198.18.10.2"  # nmos-cpp-registry
CONFIG.QUERY_API_PORT = 8010
CONFIG.ENABLE_MQTT_BROKER = False
# on-link targets so unicast destinations resolve ARP (MTL ARPs inside update_destination)
CONFIG.UNICAST_STREAM_TARGET = "198.18.10.2"
CONFIG.MULTICAST_STREAM_TARGET = "233.252.0.1"
CONFIG.SDP_PREFERENCES = {
    "channels": 2,
    "sample_rate": 48000,
    "packet_time": 1,
    "max_packet_time": 1,
    "width": 640,
    "height": 360,
    "interlace": False,
    "exactframerate": "25",
    "depth": 10,
    "sampling": "YCbCr-4:2:2",
    "colorimetry": "BT709",
    "RANGE": None,
    "TCS": "SDR",
    "TP": "2110TPN",
    "profile": "High444.12",
    "level": "2k-1",
    "sublevel": "Sublev3bpp",
    "bit_rate": 109000,
}
