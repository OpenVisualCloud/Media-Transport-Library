# SPDX-License-Identifier: BSD-3-Clause
# Copyright(c) 2026 Intel Corporation
"""TEMPORARY experiment for PR 1971, not a test: which pre-arm pad sizes and VF
quanta make RL packet 0 leave before its RTP timestamp on E830/E835.

Every row runs one GPM_SL st20p RxTxApp session with the EBU LIST capture
and asserts nothing. The row writes /tmp/mtl_exp_prearm.cfg, which the experiment
lib reads: "pad=" forces the uncut pre-arm pad, "devargs=" is appended to the VF's
devargs. The numbers are read afterwards from the logged LIST report (packet_ts_vs_rtp_ts)
and the MTL log (rl plan ... pad_size, exp pad, exp devargs).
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

ROWS = [
    (f"pad{p}-s1262", P10, f"pad={p}\n")
    for p in (1240, 1262, 1274, 1277, 1280, 1282, 1284, 1288, 1292, 1322)
]
ROWS += [(f"pad{p}-s1214", P12, f"pad={p}\n") for p in (1214, 1292)]
ROWS += [(f"pad{p}-s1187", P10_1800, f"pad={p}\n") for p in (1187, 1292)]
ROWS += [(f"pad{p}-s1132-720p50", P720_50, f"pad={p}\n") for p in (1132, 1292)]
ROWS += [(f"pad{p}-s1262-1080p59", P1080_59, f"pad={p}\n") for p in (1262, 1292)]
ROWS += [(f"pad{p}-s1262-1080p29", P1080_29, f"pad={p}\n") for p in (1262, 1292)]
ROWS += [
    (f"quanta{q}-pad1262-s1262", P10, f"pad=1262\ndevargs=quanta_size={q}\n")
    for q in (256, 1024, 4096)
]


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
    "row_id, media_file, exp_cfg",
    ROWS,
    indirect=["media_file", "exp_cfg"],
    ids=[row[0] for row in ROWS],
)
def test_exp_prearm(
    row_id,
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
        packing="GPM_SL",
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
