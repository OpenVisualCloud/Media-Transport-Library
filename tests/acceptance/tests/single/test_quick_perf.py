# SPDX-License-Identifier: BSD-3-Clause
# Copyright(c) 2026 Intel Corporation

import logging

import pytest
from mtl_engine.media_files import anc_files, audio_files, yuv_files_422rfc10
from mtl_engine.performance_monitoring import loop_time, monitor_rx_fps

logger = logging.getLogger(__name__)

FPS_59 = 60000 / 1001
TEST_TIME = 80  # The shortest run with enough stat dumps for monitor_rx_fps()
VIDEO = {
    "session_type": "st20p",
    "width": 3840,
    "height": 2160,
    "framerate": "p59",
    "pixel_format": "YUV422RFC4175PG2BE10",
    "pacing": "narrow",
    "packing": "GPM",
}
AUDIO = {"session_type": "st30p", "audio_sampling": "48kHz"}
ANC = {"session_type": "st40p", "framerate": "p59"}


@pytest.mark.smoke
@pytest.mark.tx_and_rx
@pytest.mark.parametrize(
    "media_file, session, replicas, fps",
    [
        (yuv_files_422rfc10["ParkJoy_4K_24frames"], VIDEO, 2, FPS_59),
        (audio_files["PCM24"], AUDIO, 60, 100),  # RxTxApp sends 10 ms frames
        (anc_files["text_p59"], ANC, 60, FPS_59),
    ],
    indirect=["media_file"],
    ids=["video_2160p59", "audio", "ancillary"],
)
def test_quick_perf(
    app_factory,
    hosts,
    mtl_path,
    setup_interfaces,
    media_file,
    session,
    replicas,
    fps,
    record_property,
):
    """One scheduler core sends and receives *replicas* sessions at 99 % of their rate or
    more. The loop time of the core goes to the report and fails nothing."""
    host = list(hosts.values())[0]
    # Each session has its source in hugepages: 1 GiB for all. The file is a copy.
    host.connection.execute_command(
        f"truncate -s '<{2**30 // replicas}' {media_file[1]}", shell=True
    )
    app = app_factory("rxtxapp")
    app.create_command(
        **session,
        replicas=replicas,
        input_file=media_file[1],
        nic_port_list=setup_interfaces.get_interfaces_list_single("VF"),
        test_mode="unicast",  # Multicast can flood the other hosts of a switch
        sch_session_quota=99,
        rx_mix_lcore=True,
        disable_migrate=True,
        test_time=TEST_TIME,
    )
    valid = app.execute_test(
        build=mtl_path, test_time=TEST_TIME, host=host, fail_on_error=False
    )

    lines = app.last_output.splitlines()
    ok, count, details = monitor_rx_fps(lines, fps, replicas)
    loop_ns = loop_time(lines, details["window"])
    result = f"{count}/{replicas} sessions at {fps:.2f} fps, loop {loop_ns} ns"
    logger.info(result)
    record_property("loop_ns", loop_ns)
    reason = details["window_reject_reason"] or details["session_fps_mean"]
    assert valid and ok, f"{result}: {reason}"
