# SPDX-License-Identifier: BSD-3-Clause
# Copyright(c) 2026 Intel Corporation
"""TEMPORARY experiment for PR 1971, not a test: does the order of the cut pads matter
when a pre-arm's first burst is its last, and do short pkts scale to 1292 B pads.

Every row runs one GPM_SL st20p RxTxApp session with the EBU LIST capture
and asserts nothing. The row writes /tmp/mtl_exp_prearm.cfg, which the experiment
lib reads: "pad=" forces the uncut pre-arm pad, "ethertype=" sets every pad's ethertype. The numbers are read afterwards from the logged LIST report (packet_ts_vs_rtp_ts)
and the MTL log (rl plan ... pad_size, exp pad, exp ethertype).
"""

import logging
import os

import pytest
from mtl_engine.media_files import (
    parse_fps_to_pformat,
    yuv_files,
    yuv_files_422rfc10,
    yuv_files_input_formats,
)

logger = logging.getLogger(__name__)

EXP_FRAMES = 10
EXP_CFG = "/tmp/mtl_exp_prearm.cfg"

P10 = yuv_files_422rfc10["Penguin_1080p"]  # GPM_SL NORMAL 1262 B
P12 = yuv_files_input_formats["yuv422p12le"]  # GPM_SL NORMAL 1214 B
P10_1800 = dict(P10, width=1800)  # GPM_SL NORMAL 1187 B
P720_50 = yuv_files["i720p50"]  # GPM_SL NORMAL 1132 B, line tail 1122 B
P1080_59 = yuv_files["i1080p59"]  # 1262 B at 59.94 fps
P1080_29 = yuv_files["i1080p29"]  # 1262 B at 29.97 fps

P10_1152 = dict(P10, width=1152)  # GPM_SL NORMAL 1022 B
P10_1230 = dict(P10, width=1230)  # GPM_SL NORMAL 1087 B
BPM = "BPM"
SL = "GPM_SL"

# (id, media, packing, cfg); cut order and forced late entry on the lifted 1262 B stream
# and the unlifted BPM 1322 B one, then short pkts on their own and on 1292 B pads
ROWS = []
for name, media, packing in (("s1262", P10, SL), ("bpm1322", P10, BPM)):
    for late in (0, 24, 12):
        for first in (1, 0):
            cfg = f"cuts_first={first}\nlate_pads={late}\n"
            row = f"{name}-late{late}-cuts{'first' if first else 'last'}"
            ROWS.append((row, media, packing, cfg))
for name, media in (("s1022", P10_1152), ("s1087", P10_1230)):
    for pad in (int(name[1:]), 1292):
        ROWS.append((f"{name}-pad{pad}", media, SL, f"pad={pad}\n"))


@pytest.fixture(autouse=True)
def _exp_capture_frames(test_config):
    """More LIST frames than the nightly; runs before pcap_capture reads it."""
    capture_cfg = test_config.get("capture_cfg")
    if capture_cfg is not None and capture_cfg.get("enable", True):
        capture_cfg["frames_number"] = EXP_FRAMES


@pytest.fixture
def exp_cfg(request):
    with open(EXP_CFG, "w") as f:
        f.write(request.param)
    yield request.param
    os.remove(EXP_CFG)


@pytest.mark.parametrize(
    "row_id, media_file, packing, exp_cfg",
    ROWS,
    indirect=["media_file", "exp_cfg"],
    ids=[row[0] for row in ROWS],
)
def test_exp_prearm(
    row_id,
    packing,
    exp_cfg,
    app_factory,
    hosts,
    test_time,
    mtl_path,
    setup_interfaces,
    test_config,
    media_file,
    pcap_capture,
):
    media_info, media_path = media_file
    host = list(hosts.values())[0]
    logger.info(
        "EXP-PREARM row %s: %sx%s %s cfg %r",
        row_id,
        media_info["width"],
        media_info["height"],
        media_info["format"],
        exp_cfg,
    )
    app = app_factory("rxtxapp")
    app.create_command(
        session_type="st20p",
        nic_port_list=setup_interfaces.get_interfaces_list_single(
            test_config.get("interface_type", "VF")
        ),
        test_mode="multicast",
        packing=packing,
        pacing="narrow",
        width=media_info["width"],
        height=media_info["height"],
        framerate=parse_fps_to_pformat(media_info["fps"]),
        pixel_format=media_info["file_format"],
        transport_format=media_info["format"],
        input_file=media_path,
        test_time=test_time,
    )
    app.execute_test(
        build=mtl_path,
        test_time=test_time,
        host=host,
        compliance=pcap_capture,
        fail_on_error=False,
    )
