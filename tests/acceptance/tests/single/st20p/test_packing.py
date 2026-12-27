# SPDX-License-Identifier: BSD-3-Clause
# Copyright(c) 2026 Intel Corporation

import pytest
from common.nicctl import InterfaceSetup
from mtl_engine import ip_pools
from mtl_engine.media_files import yuv_files_422rfc10
from mtl_engine.pcap_compliance import TimingNonCompliance
from mtl_engine.stash import set_issue

pytestmark = pytest.mark.verified


@pytest.mark.nightly
@pytest.mark.parametrize(
    "application",
    [
        "rxtxapp",
        pytest.param(
            "ffmpeg",
            marks=pytest.mark.skip(
                reason="FFmpeg does not support packing mode selection"
            ),
        ),
        pytest.param(
            "gstreamer",
            marks=pytest.mark.skip(
                reason="GStreamer does not support packing mode selection"
            ),
        ),
    ],
)
@pytest.mark.tx_side
@pytest.mark.parametrize("packing", ["BPM", "GPM", "GPM_SL"])
@pytest.mark.parametrize(
    "media_file",
    [
        yuv_files_422rfc10["Penguin_720p"],
        yuv_files_422rfc10["Penguin_1080p"],
        yuv_files_422rfc10["Penguin_4K"],
        yuv_files_422rfc10["Penguin_8K"],
    ],
    indirect=["media_file"],
    ids=["Penguin_720p", "Penguin_1080p", "Penguin_4K", "Penguin_8K"],
)
def test_st20p_packing(
    application,
    app_factory,
    hosts,
    mtl_path,
    setup_interfaces: InterfaceSetup,
    test_config,
    test_time,
    packing,
    pcap_capture,
    output_files,
    media_integrity,
    media_file,
    nic_family,
    request,
):
    """Test each packetizer across representative frame geometry."""
    media_file_info, media_file_path = media_file
    rx_output = output_files.register(f"{media_file_path}.out")
    host = list(hosts.values())[0]
    interfaces_list = setup_interfaces.get_interfaces_list_single(
        test_config.get("interface_type", "VF")
    )

    config_params = {
        "session_type": "st20p",
        "nic_port_list": interfaces_list,
        "source_ip": ip_pools.tx[0],
        "destination_ip": ip_pools.rx[0],
        "port": 20000,
        "width": media_file_info["width"],
        "height": media_file_info["height"],
        "framerate": f"p{media_file_info['fps']}",
        "pixel_format": media_file_info["file_format"],
        "transport_format": media_file_info["format"],
        "input_file": media_file_path,
        "output_file": rx_output,
        "test_mode": "multicast",
        "packing": packing,
        "test_time": test_time,
    }

    height = media_file_info.get("height", 0)
    if height >= 2160:
        actual_test_time = max(test_time, 12)
    else:
        actual_test_time = max(test_time, 8)

    app = app_factory(application)
    app.create_command(**config_params)
    try:
        app.execute_test(
            build=mtl_path,
            test_time=actual_test_time,
            host=host,
            compliance=pcap_capture,
            integrity=media_integrity,
        )
    except TimingNonCompliance:  # lost packets or bad content raise AssertionError
        # These cards send the short packets of this stream in pairs.
        if nic_family in ("e830", "e835") and packing == "GPM_SL" and height == 720:
            reason = "SDBQ-4622 - VRX is over the narrow limit"
            set_issue(f"XFAIL: {reason}")
            # Not before the run: pytest-check applies the mark to each failure.
            request.node.add_marker(pytest.mark.xfail(reason=reason))
        raise
