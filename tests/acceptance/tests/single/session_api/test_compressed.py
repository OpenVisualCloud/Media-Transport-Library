# SPDX-License-Identifier: BSD-3-Clause
# Copyright(c) 2026 Intel Corporation
"""Compressed video, ST 2110-22 with JPEG XS, through ``mtl_session.h``.

JPEG XS loses information, so no test compares the pictures. Each run checks the rate,
and that the sessions use the JPEG XS plugin and not another one.
"""

import pytest
from mtl_engine import ip_pools
from mtl_engine.media_files import (
    yuv_files_422p10le,
    yuv_files_interlace_422p10le,
    yuv_files_st22p_input_formats,
)

pytestmark = [pytest.mark.nightly, pytest.mark.tx_and_rx]

JPEG_XS = {
    "session_type": "st22p",
    "codec": "JPEG-XS",
    "quality": "speed",
    "codec_threads": 2,
    "test_time": 90,  # the start of the plugin takes up to 10 s
}
FORMATS = {**yuv_files_422p10le, **yuv_files_st22p_input_formats}
penguin_1080p = pytest.mark.parametrize(
    "media_file",
    [yuv_files_422p10le["Penguin_1080p"]],
    ids=["Penguin_1080p"],
    indirect=True,
)


@penguin_1080p
@pytest.mark.parametrize(
    "fps",
    "p23 p24 p25 p29 p30 p50 p59 p60 p100 p119 p120".split(),
)
def test_fps(stream, fps):
    """Each frame rate arrives. The codec needs more threads for the high ones."""
    stream(**JPEG_XS | {"codec_threads": 16}, framerate=fps)


@pytest.mark.parametrize(
    "media_file", FORMATS.values(), ids=FORMATS.keys(), indirect=True
)
def test_format(stream, media_file):
    """Each frame format that the encoder takes arrives."""
    # The encoder refuses 4:2:0 with "speed".
    is_420 = media_file[0]["file_format"] == "YUV420PLANAR8"
    stream(**JPEG_XS | {"quality": "quality" if is_420 else "speed"})


@penguin_1080p
def test_quality(stream):
    """The encoder accepts the other quality setting. "speed" is in the other tests.

    Nothing checks that the setting has an effect.
    """
    stream(**JPEG_XS | {"quality": "quality"})


@pytest.mark.parametrize(
    "media_file",
    yuv_files_interlace_422p10le.values(),
    ids=yuv_files_interlace_422p10le.keys(),
    indirect=True,
)
def test_interlace(stream):
    """Each field is a picture of its own for the codec."""
    app = stream(**JPEG_XS, interlaced=True)
    first, second = app.rx_fields()
    assert first and second, f"{first} first and {second} second fields arrived"


@penguin_1080p
def test_unicast(stream):
    """A unicast stream arrives. The other tests send multicast."""
    stream(**JPEG_XS, test_mode="unicast")


@penguin_1080p
def test_redundant(stream, setup_interfaces):
    """ST 2022-7: one session has two legs, and each of them carries the stream."""
    app = stream(
        **JPEG_XS,
        # The first two on one PF send, the others on the second PF receive.
        nic_port_list=setup_interfaces.get_interfaces_list_single("VF", count=4),
        redundant=True,
        source_ip=ip_pools.tx[0],
        source_ip_r=ip_pools.tx_r[0],
        destination_ip=ip_pools.rx_multicast[0],
        destination_ip_r=ip_pools.rx_multicast[1],
    )
    app.assert_redundant_paths()
