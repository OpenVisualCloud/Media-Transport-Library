# SPDX-License-Identifier: BSD-3-Clause
# Copyright(c) 2026 Intel Corporation

from fractions import Fraction

import pytest
from common.nicctl import InterfaceSetup
from mtl_engine.integrity import get_frame_sample_number
from mtl_engine.media_files import (
    anc_files,
    audio_files,
    pformat_to_exact_fps,
    yuv_files_422p10le,
)

# The RX logs one line per buffer, so the run is kept short.
MAX_TEST_TIME = 30

# The media clock of ST 2110-20 and ST 2110-40 RTP timestamps, in Hz.
VIDEO_CLOCK_HZ = 90000


def pts_errors(pts: list[int | None], frame_s: Fraction, clock_hz: int) -> list[str]:
    """The PTS is the RTP timestamp unwrapped to MTL time, in ns: on the media
    clock, beyond the first RTP wrap, and a whole number of frame periods after
    the one before."""
    if None in pts:
        return ["an RX buffer has no PTS"]
    if len(pts) < 2:
        return [f"{len(pts)} RX buffer PTS logged, expected >= 2"]
    errors = []
    # Whole ticks rounded to ns: PTS * clock_hz is within clock_hz / 2 of whole s.
    off = [
        p for p in pts if min(p * clock_hz % 10**9, -p * clock_hz % 10**9) > clock_hz
    ]
    if off:
        errors.append(
            f"{len(off)} of {len(pts)} PTS are off the {clock_hz} Hz media clock, "
            f"first {off[0]} ns"
        )
    if pts[0] * clock_hz <= 2**32 * 10**9:
        errors.append(f"PTS {pts[0]} ns is not past the first RTP wrap")
    # On the media clock the ticks are exact. Each RTP timestamp is a frame time
    # rounded to a tick, so k frames step less than a tick off k periods.
    ticks = [(p * clock_hz + 10**9 // 2) // 10**9 for p in pts]
    period = frame_s * clock_hz
    steps = [b - a for a, b in zip(ticks, ticks[1:])]
    bad = [
        d
        for d in steps
        if round(d / period) < 1 or abs(d - round(d / period) * period) >= 1
    ]
    if bad:
        errors.append(
            f"{len(bad)} of {len(steps)} PTS steps are not whole {period} tick "
            f"frame periods, first {bad[0]} ticks"
        )
    return errors


def _session(session_type: str, info: dict) -> dict:
    if session_type == "st20p":
        return dict(
            width=info["width"],
            height=info["height"],
            framerate=f"p{info['fps']}",
            pixel_format=info["file_format"],
            transport_format=info["format"],
        )
    if session_type == "st30p":
        return dict(
            audio_format=info["format"],
            audio_channels=["ST"],
            audio_sampling="48kHz",
            audio_ptime="1",
        )
    return dict(framerate=info["fps"])


def _frame_and_clock(session_type: str, session: dict) -> tuple[Fraction, int]:
    """The frame period in s and the media clock in Hz of a session."""
    if session_type == "st30p":
        sampling = session["audio_sampling"]
        clock_hz = int(sampling.removesuffix("kHz")) * 1000
        samples = get_frame_sample_number(sampling, session["audio_ptime"])
        return Fraction(samples, clock_hz), clock_hz
    return 1 / Fraction(pformat_to_exact_fps(session["framerate"])), VIDEO_CLOCK_HZ


@pytest.mark.nightly
@pytest.mark.parametrize(
    ("session_type", "media_file"),
    [
        ("st20p", yuv_files_422p10le["Penguin_1080p"]),
        ("st30p", audio_files["PCM24"]),
        ("st40p", anc_files["text_p29"]),
    ],
    indirect=["media_file"],
    ids=["st20p", "st30p", "st40p"],
)
@pytest.mark.rx_side
def test_gstreamer_rx_pts(
    session_type,
    app_factory,
    hosts,
    mtl_path,
    setup_interfaces: InterfaceSetup,
    test_time,
    test_config,
    media_file,
):
    """The RX buffer PTS is the RTP timestamp in MTL time, the time
    use-pts-for-pacing takes."""
    media_file_info, media_file_path = media_file
    host = list(hosts.values())[0]
    session = _session(session_type, media_file_info)

    app = app_factory("gstreamer")
    app.create_command(
        session_type=session_type,
        nic_port_list=setup_interfaces.get_interfaces_list_single(
            test_config.get("interface_type", "VF")
        ),
        test_mode="multicast",
        input_file=media_file_path,
        rx_pts_log=True,
        **session,
    )
    app.execute_test(build=mtl_path, test_time=min(test_time, MAX_TEST_TIME), host=host)

    frame_s, clock_hz = _frame_and_clock(session_type, session)
    errors = pts_errors(app.rx_buffer_pts_ns(), frame_s, clock_hz)
    assert not errors, "; ".join(errors)
