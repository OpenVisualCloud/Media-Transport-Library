# SPDX-License-Identifier: BSD-3-Clause
# Copyright(c) 2026 Intel Corporation
"""Audio, ST 2110-30, through ``mtl_session.h``.

Each stream must be compliant on the wire and arrive unchanged.
"""

import pytest
from mtl_engine.media_files import audio_files

pytestmark = [pytest.mark.nightly, pytest.mark.tx_and_rx]

AUDIO = {"session_type": "st30p", "audio_sampling": "48kHz", "audio_ptime": "1"}
all_formats = pytest.mark.parametrize(
    "media_file", audio_files.values(), ids=audio_files.keys(), indirect=True
)


@pytest.mark.parametrize(
    "media_file, channels",
    [
        pytest.param(
            audio_files[name],
            channels,
            id=f"{name}-{channels}",
        )
        for name in audio_files
        for channels in ("M", "DM", "ST", "LtRt", "51", "71", "222", "SGRP")
        # 24 channels of 1 ms fit in one packet only with 8 bits.
        if channels != "222" or name == "PCM8"
    ],
    indirect=["media_file"],
)
def test_channels(stream, pcap_capture, media_integrity, channels):
    """Each channel group, with each sample format."""
    stream(
        **AUDIO,
        compliance=pcap_capture,
        integrity=media_integrity,
        audio_channels=[channels],
    )


@all_formats
@pytest.mark.parametrize("ptime", ["1", "0.12", "0.25", "0.33", "4"])
def test_packet_time(stream, pcap_capture, media_integrity, ptime):
    """Each packet time, with each sample format."""
    stream(
        **AUDIO | {"audio_ptime": ptime},
        compliance=pcap_capture,
        integrity=media_integrity,
    )


@all_formats
def test_96khz(stream, pcap_capture, media_integrity):
    """The other sampling rate, with each sample format.

    Only the compliance check sees the rate, and EBU LIST has no PCM8. So a PCM8 stream
    with 48 kHz passes too.
    """
    stream(
        **AUDIO | {"audio_sampling": "96kHz"},
        compliance=pcap_capture,
        integrity=media_integrity,
    )
