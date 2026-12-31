# SPDX-License-Identifier: BSD-3-Clause
# Copyright(c) 2026 Intel Corporation
"""The FFmpeg devices that use ``mtl_session.h``, over the kernel loopback.

The subject is the devices, so the tests call FFmpeg itself and not an application
adapter. FFmpeg makes the content: no media file, NIC or VF is needed.
"""

import re
import time

import pytest
from mtl_engine import ip_pools
from mtl_engine.const import FFMPEG_EXE
from mtl_engine.execute import run, sh

VIDEO = "-f lavfi -i testsrc2=size=640x360:rate=25 -frames:v 50"
RAW_VIDEO = f"{VIDEO} -pix_fmt yuv422p10le"
VIDEO_RX = "-video_size 640x360 -pix_fmt yuv422p10le -fps 25 -f mtl_session_video -i -"


class Loopback:
    """FFmpeg on one host, with a directory and a UDP port for one test."""

    def __init__(self, host, build):
        self.host = host
        self.build = build
        self.dir = sh(host, "mktemp -d").strip()
        self.udp_port = sh(
            host,
            "python3 -c 'import socket; s = socket.socket(type=socket.SOCK_DGRAM); "
            's.bind(("", 0)); print(s.getsockname()[1])\'',
        ).strip()

    def leg(self, direction):
        return (
            f"-p_port kernel:lo -p_{direction}_ip {ip_pools.rx_multicast[0]} "
            f"-udp_port {self.udp_port}"
        )

    def ffmpeg(self, args, **kwargs):
        return run(
            f"{FFMPEG_EXE} -nostdin -hide_banner -y {args}",
            cwd=self.build,
            host=self.host,
            **kwargs,
        )

    def make(self, args):
        """Run FFmpeg, which must succeed."""
        process = self.ffmpeg(args)
        assert process.return_code == 0, process.stdout_text

    def frames(self, args, name):
        """The frames that FFmpeg makes from *args*: (pts, duration, MD5)."""
        self.make(f"{args} -f framemd5 {self.dir}/{name}")
        return self.read(name)

    def read(self, name):
        rows = [
            line.split(",")
            for line in sh(self.host, f"cat {self.dir}/{name}").splitlines()
            if not line.startswith("#")
        ]
        return [(int(row[2]), int(row[3]), row[5].strip()) for row in rows]

    def _wait_for_socket(self, receiver, output):
        """Wait until the process that writes *output* has its UDP socket."""
        deadline = time.monotonic() + 30
        while receiver.running and time.monotonic() < deadline:
            sockets = sh(self.host, f"ss -Huanp 'sport = :{self.udp_port}'")
            for pid in set(re.findall(r"pid=(\d+)", sockets)):
                if output in sh(
                    self.host, f"tr '\\0' ' ' < /proc/{pid}/cmdline", check=False
                ):
                    return
            time.sleep(0.2)
        pytest.fail("The receiver did not open its socket")

    def transfer(self, rx, *senders, timeout_s=2):
        """Start a receiver, run *senders* one after the other, return its frames."""
        output = f"{self.dir}/received"
        receiver = self.ffmpeg(
            f"{self.leg('rx')} -timeout_s {timeout_s} -init_retry 15 {rx} "
            f"-f framemd5 {output}",
            background=True,
        )
        try:
            self._wait_for_socket(receiver, output)
            for sender in senders:
                self.make(sender)
            receiver.wait(timeout=60)
        finally:
            if receiver.running:
                receiver.kill(wait=None)
        assert receiver.return_code == 0, receiver.stdout_text
        return self.read("received")


@pytest.fixture
def loopback(hosts, mtl_path):
    loop = Loopback(list(hosts.values())[0], mtl_path)
    yield loop
    sh(loop.host, f"rm -rf {loop.dir}")


def gaps(frames):
    """(index, length) of each gap in the timestamps."""
    return [
        (i, after[0] - before[0] - before[1])
        for i, (before, after) in enumerate(zip(frames, frames[1:]), 1)
        if after[0] != before[0] + before[1]
    ]


def check_content(sent, received):
    """The received frames are the sent ones."""
    want, got = [f[2] for f in sent], [f[2] for f in received]
    assert len(got) == len(want), f"{len(got)} of {len(want)} frames came"
    wrong = [i for i, pair in enumerate(zip(want, got)) if pair[0] != pair[1]]
    assert not wrong, f"wrong frames: {wrong}"


@pytest.mark.nightly
@pytest.mark.tx_and_rx
def test_video(loopback):
    """Raw video arrives unchanged.

    Send 50 pictures from ``mtl_session_video`` to ``mtl_session_video``. The MD5 of each
    received picture is that of the sent one, and the timestamps have no gap.
    """
    sent = loopback.frames(RAW_VIDEO, "sent")
    received = loopback.transfer(
        VIDEO_RX, f"{RAW_VIDEO} {loopback.leg('tx')} -f mtl_session_video -"
    )
    check_content(sent, received)
    assert gaps(received) == []


@pytest.mark.nightly
@pytest.mark.tx_and_rx
def test_audio(loopback):
    """Audio arrives unchanged, and its end is silence up to a full frame.

    Send 1.005 s of a tone, which are 100 frames of 480 samples and a half one. All 101
    frames arrive. The last one is equal to the half one with silence behind it.
    """
    tone = "-f lavfi -i sine=duration=1.005:sample_rate=48000 -ac 2 -c:a pcm_s24be"
    sent = loopback.frames(f"{tone} -af asetnsamples=480:pad=1", "sent")
    assert len(sent) == 101
    received = loopback.transfer(
        "-f mtl_session_audio -i - -c copy",
        f"{tone} {loopback.leg('tx')} -f mtl_session_audio -",
    )
    check_content(sent, received)
    assert gaps(received) == []


@pytest.mark.nightly
@pytest.mark.tx_and_rx
def test_h264_copy(loopback):
    """An H.264 stream passes ``mtl_session_compressed`` unchanged with ``-c copy``.

    The MD5 of each received packet is that of the sent one. A receiver that finds no
    key frame writes nothing, and the test fails.
    """
    stream = f"{loopback.dir}/in.h264"
    loopback.make(f"{VIDEO} -pix_fmt yuv420p -c:v libopenh264 {stream}")
    source = f"-r 25 -i {stream} -c copy"
    received = loopback.transfer(
        "-video_size 640x360 -fps 25 -st22_codec h264 "
        "-f mtl_session_compressed -i - -c copy",
        f"{source} {loopback.leg('tx')} -f mtl_session_compressed -",
    )
    check_content(loopback.frames(source, "sent"), received)
    assert gaps(received) == []


@pytest.mark.nightly
@pytest.mark.rx_side
def test_timestamps_of_two_senders(loopback):
    """The pause between two senders is one gap in the timestamps of the receiver.

    Run the same sender twice. The timestamps have one gap: more than 0.2 s, because a
    new process has to start, and not longer than both senders took. The pictures before
    it and after it are those of the two senders.
    """
    sent = loopback.frames(RAW_VIDEO, "sent")
    sender = f"{RAW_VIDEO} {loopback.leg('tx')} -f mtl_session_video -"
    start = time.monotonic()
    # Less than the 10 s after which FFmpeg cuts out a gap.
    received = loopback.transfer(VIDEO_RX, sender, sender, timeout_s=9)
    elapsed = time.monotonic() - start

    found = gaps(received)
    assert len(found) == 1, f"gaps: {found}"
    second, length = found[0]
    assert 5 < length < elapsed * 25
    check_content(sent, received[:second])
    check_content(sent, received[second:])


@pytest.mark.nightly
@pytest.mark.tx_side
def test_refused_option(loopback):
    """An option that ``mtl_session.h`` cannot do is an error, and is not ignored."""
    sender = loopback.ffmpeg(
        f"{RAW_VIDEO} {loopback.leg('tx')} -pacing_way tsc -f mtl_session_video -"
    )
    assert sender.return_code != 0
    assert "-pacing_way is not possible with this device" in sender.stdout_text


@pytest.mark.nightly
@pytest.mark.tx_side
def test_refused_interlaced(loopback):
    """Interlaced video is an error, which names the filter that helps."""
    sender = loopback.ffmpeg(
        f"{RAW_VIDEO} -vf setfield=tff {loopback.leg('tx')} -f mtl_session_video -"
    )
    assert sender.return_code != 0
    assert "add -vf bwdif" in sender.stdout_text


@pytest.mark.nightly
@pytest.mark.tx_side
def test_refused_mp4_stream(loopback):
    """H.264 as MP4 stores it is an error, which names the filter that helps."""
    stream = f"{loopback.dir}/in.mp4"
    loopback.make(f"{VIDEO} -pix_fmt yuv420p -c:v libopenh264 {stream}")
    sender = loopback.ffmpeg(
        f"-i {stream} -c copy {loopback.leg('tx')} -f mtl_session_compressed -"
    )
    assert sender.return_code != 0
    assert "-bsf:v h264_mp4toannexb" in sender.stdout_text
