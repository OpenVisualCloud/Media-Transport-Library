# SPDX-License-Identifier: BSD-3-Clause
# Copyright(c) 2026 Intel Corporation
"""``RxTxApp --session_api`` ends with an error if a stream has the wrong rate.

The other tests of this directory trust its exit code. These streams run over kernel:lo.
"""

import errno

import pytest
from mtl_engine.media_files import anc_files, yuv_files_422rfc10

pytestmark = pytest.mark.nightly

# The performance tests take the code of -EIO for a crash, so a wrong rate has its own.
WRONG_RATE = 256 - errno.ERANGE
VIDEO = yuv_files_422rfc10["ParkJoy_1080p"]
LO = {"nic_port_list": ["kernel:lo", "kernel:lo"], "test_mode": "kernel"}


@pytest.fixture
def run(application, hosts, mtl_path):
    """A function that runs the command of *application*, and does not judge it."""

    def run_command(test_time):
        application.execute_test(
            build=mtl_path,
            test_time=test_time,
            host=next(iter(hosts.values())),
            fail_on_error=False,
        )
        return application.last_return_code, application.last_output

    return run_command


@pytest.mark.rx_side
@pytest.mark.parametrize("rx_fps", ["p50", "p25"])
@pytest.mark.parametrize(
    "session_type, media_file",
    [("st20p", VIDEO), ("st40p", anc_files["text_p50"])],
    ids=["st20p", "st40p"],
    indirect=["media_file"],
)
def test_receiver_rate(application, run, media_file, session_type, rx_fps):
    """A receiver for 25 fps fails with a stream of 50 fps."""
    info, path = media_file
    picture = {key: info[key] for key in ("width", "height") if key in info}
    application.create_command(
        **LO,
        **picture,
        session_type=session_type,
        input_file=path,
        framerate="p50",
        test_time=10,
    )
    application.config["rx_sessions"][0][session_type][0]["fps"] = rx_fps
    code, output = run(10)
    assert code == (WRONG_RATE if rx_fps == "p25" else 0)
    assert ("FAILED: the rate is" in output) == (rx_fps == "p25")


@pytest.mark.tx_side
@pytest.mark.parametrize("stalled", [False, True], ids=["steady", "stalled"])
@pytest.mark.parametrize("media_file", [VIDEO], ids=["ParkJoy_1080p"], indirect=True)
def test_sender_rate(application, run, media_file, stalled):
    """A sender without a receiver fails if it stands still for 4 of 12 s."""
    info, path = media_file
    application.create_command(
        **LO,
        session_type="st20p",
        direction="tx",
        input_file=path,
        width=info["width"],
        height=info["height"],
        framerate="p50",
        test_time=12,
    )
    if stalled:
        application.command = (
            f"sh -c '{application.command} & app=$!; sleep 5; kill -STOP $app; "
            "sleep 4; kill -CONT $app; wait $app'"
        )
    code, output = run(12)
    assert code == (WRONG_RATE if stalled else 0)
    assert ("FAILED: the rate is" in output) == stalled
