# SPDX-License-Identifier: BSD-3-Clause
# Copyright(c) 2026 Intel Corporation
"""Sessions of different media in one instance of MTL, through ``mtl_session.h``."""

import pytest
from mtl_engine.media_files import anc_files, audio_files, yuv_files


@pytest.mark.nightly
@pytest.mark.tx_and_rx
@pytest.mark.parametrize(
    "media_file", [yuv_files["i1080p59"]], ids=["i1080p59"], indirect=True
)
def test_video_audio_anc(stream, hosts, media, media_file, media_integrity):
    """Video, audio and ANC run at once over kernel:lo; video and audio stay unchanged."""
    source = next(iter(hosts.values())).connection.path(media)
    audio, anc = audio_files["PCM24"], anc_files["text_p50"]
    stream(
        integrity=media_integrity,
        nic_port_list=["kernel:lo", "kernel:lo"],
        test_mode="kernel",
        test_time=90,
        sessions=[
            {"session_type": "st20p"},
            {
                "session_type": "st30p",
                "audio_format": audio["format"],
                "audio_sampling": "48kHz",
                "input_file": str(source / audio["filename"]),
                "output_file": f"{media_file[1]}.audio.out",
            },
            {
                "session_type": "ancillary",
                "ancillary_url": str(source / anc["filename"]),
                "ancillary_fps": anc["fps"],
            },
        ],
    )
