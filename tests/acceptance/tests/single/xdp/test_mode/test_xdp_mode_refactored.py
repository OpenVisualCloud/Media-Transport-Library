# SPDX-License-Identifier: BSD-3-Clause
# Copyright(c) 2026 Intel Corporation
"""Refactored: native_af_xdp mixed media (st20p + st30p + ancillary).

Mirrors ``test_xdp_mode.py`` using the multi-session ``sessions=[...]`` API.
"""

import pytest
from common.nicctl import InterfaceSetup
from mtl_engine.media_files import (
    anc_files,
    audio_files,
    parse_fps_to_pformat,
    yuv_files,
)


@pytest.mark.nightly
@pytest.mark.refactored
@pytest.mark.parametrize("test_mode", ["multicast", "unicast"])
@pytest.mark.parametrize("video_format", ["i1080p59"])
@pytest.mark.parametrize("replicas", [1, 4])
def test_xdp_mode_refactored(
    hosts,
    mtl_path,
    media,
    test_time,
    test_mode,
    video_format,
    replicas,
    application,
    setup_interfaces: InterfaceSetup,
):
    """Refactored test for xdp mode.

    No EBU LIST compliance: the XDP program takes the packets before a capture of the
    receive port sees them.

    :param hosts: Mapping of host objects from the topology configuration.
    :param mtl_path: Path to the MTL build directory on the remote host.
    :param media: Path to the media files directory on the remote host.
    :param test_time: Duration to run the streaming pipeline, in seconds.
    :param test_mode: Transport mode parameter (e.g. ``unicast``, ``multicast``, ``kernel``).
    :param video_format: Test fixture / parametrized value.
    :param replicas: Number of session replicas to spawn.
    :param application: Media application driver fixture (currently ``RxTxApp``).
    :param setup_interfaces: Finds the kernel interfaces of the test ports.
    """
    video_file = yuv_files[video_format]
    audio_file = audio_files["PCM24"]
    ancillary_file = anc_files["text_p50"]
    host = list(hosts.values())[0]
    ports, addresses = setup_interfaces.get_native_af_xdp_interfaces()
    # native_af_xdp + multi-session init is slower than VF.
    test_time = max(test_time, 90)

    application.create_command(
        nic_port_list=ports,
        source_ip=addresses[0] if test_mode == "unicast" else None,
        destination_ip=addresses[1] if test_mode == "unicast" else None,
        test_mode=test_mode,
        replicas=replicas,
        test_time=test_time,
        sessions=[
            {
                "session_type": "st20p",
                "width": video_file["width"],
                "height": video_file["height"],
                "framerate": parse_fps_to_pformat(video_file["fps"]),
                "pixel_format": video_file["file_format"],
                "transport_format": video_file["format"],
                # No output_file: an RX destination is opened fopen(url, "wb"),
                # which here would truncate the shared /mnt/media master asset.
                "input_file": str(host.connection.path(media, video_file["filename"])),
            },
            {
                "session_type": "st30p",
                "audio_format": "PCM24",
                "audio_channels": ["U02"],
                "audio_sampling": "48kHz",
                "audio_ptime": "1",
                "input_file": str(host.connection.path(media, audio_file["filename"])),
            },
            {
                "session_type": "ancillary",
                "type_mode": "frame",
                "ancillary_format": "closed_caption",
                "ancillary_fps": ancillary_file["fps"],
                "ancillary_url": str(
                    host.connection.path(media, ancillary_file["filename"])
                ),
            },
        ],
    )

    application.execute_test(
        build=mtl_path,
        test_time=test_time,
        host=host,
    )
