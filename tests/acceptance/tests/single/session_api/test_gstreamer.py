# SPDX-License-Identifier: BSD-3-Clause
# Copyright(c) 2026 Intel Corporation
"""The GStreamer elements that use ``mtl_session.h``, over the kernel loopback.

As with the FFmpeg devices, the tests call the program itself. GStreamer makes the
content: no media file, NIC or VF is needed.
"""

import pytest
from mtl_engine.const import GSTREAMER_LIB_PATH
from mtl_engine.execute import sh

from .conftest import Loopback

VIDEO = (
    "videotestsrc num-buffers=50 pattern=ball ! "
    "video/x-raw,format=v210,width=1280,height=720,framerate=25/1"
)


class GStreamerLoopback(Loopback):
    PROGRAM = f"gst-launch-1.0 --gst-plugin-path={GSTREAMER_LIB_PATH}"

    def leg(self):
        return f"dev-port=kernel:lo ip={self.group} udp-port={self.udp_port}"

    def writer(self, name):
        """The end of a pipeline that writes a file for each frame.

        A line of v210 has padding with any content, so the file has another format.
        """
        sh(self.host, f"mkdir {self.dir}/{name}")
        return (
            "videoconvert ! video/x-raw,format=I422_10LE ! "
            f"multifilesink location={self.dir}/{name}/%03d"
        )

    def read(self, name):
        """The MD5 of each frame."""
        lines = sh(self.host, f"md5sum {self.dir}/{name}/*").splitlines()
        return [line.split()[0] for line in lines]


@pytest.fixture
def loopback(hosts, mtl_path):
    with GStreamerLoopback(list(hosts.values())[0], mtl_path) as loop:
        yield loop


@pytest.mark.nightly
@pytest.mark.tx_and_rx
def test_video(loopback):
    """v210 video arrives unchanged.

    Send 50 pictures from ``mtl_session_video_tx`` to ``mtl_session_video_rx`` in another
    process. 1280 is no multiple of the 6 pixels of a v210 group, so the end of each line
    is tested too. The MD5 of each received picture is that of the sent one.
    """
    loopback.make(f"{VIDEO} ! {loopback.writer('sent')}")
    loopback.transfer(
        f"mtl_session_video_rx num-buffers=50 timeout=15 {loopback.leg()} "
        f"rx-width=1280 rx-height=720 rx-fps=25/1 ! {loopback.writer('received')}",
        f"{loopback.dir}/received",
        f"{VIDEO} ! mtl_session_video_tx {loopback.leg()}",
    )
    sent, received = loopback.read("sent"), loopback.read("received")
    assert len(set(sent)) == 50, "the sent pictures must differ"
    assert len(received) == 50, f"{len(received)} of 50 pictures came"
    wrong = [i for i, pair in enumerate(zip(sent, received)) if pair[0] != pair[1]]
    assert not wrong, f"wrong pictures: {wrong}"


@pytest.mark.nightly
@pytest.mark.tx_side
def test_wrong_setting(loopback):
    """A wrong setting ends the pipeline with an error that names it."""
    sender = loopback.start(
        f"{VIDEO} ! mtl_session_video_tx {loopback.leg()} payload-type=200"
    )
    assert sender.return_code != 0
    assert "payload_type is 200: it is 1 to 127" in sender.stdout_text


@pytest.mark.nightly
@pytest.mark.rx_side
def test_no_sender(loopback):
    """Without a sender the receiver warns with the address, and ends after ``timeout``."""
    receiver = loopback.start(
        f"mtl_session_video_rx timeout=3 {loopback.leg()} ! fakesink"
    )
    assert receiver.return_code == 0, receiver.stdout_text
    assert f"nothing from {loopback.group}:{loopback.udp_port}" in receiver.stdout_text
    assert "No frame came in 3 s: the stream ends" in receiver.stdout_text


@pytest.mark.nightly
@pytest.mark.tx_side
def test_older_element(loopback):
    """An element of the older plugin in the same program is an error that says so."""
    sender = loopback.start(
        f"{VIDEO} ! mtl_session_video_tx {loopback.leg()} "
        f"{VIDEO} ! mtl_st20p_tx {loopback.leg()} dev-ip=127.0.0.1 payload-type=112"
    )
    assert sender.return_code != 0
    assert "cannot run in the same program" in sender.stdout_text
