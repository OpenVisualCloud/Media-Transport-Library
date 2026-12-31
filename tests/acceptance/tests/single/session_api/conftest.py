# SPDX-License-Identifier: BSD-3-Clause
# Copyright(c) 2026 Intel Corporation
"""What the tests of this directory share.

RxTxApp with the sessions of ``mtl_session.h``, and the kernel loopback between two
processes of a program that has a plugin.
"""

import logging
import os
import re
import time

import pytest
from mtl_engine import ip_pools
from mtl_engine.const import RXTXAPP_PATH
from mtl_engine.execute import run, sh
from mtl_engine.integrity_session import NO_INTEGRITY
from mtl_engine.media_files import parse_fps_to_pformat
from mtl_engine.pcap_compliance import NO_COMPLIANCE
from mtl_engine.rxtxapp import RxTxApp

logger = logging.getLogger(__name__)

# Only the new sessions print this line.
SENDER_RE = re.compile(r"app_tx_(\w+)_frames\(\d+\), sent (\d+) late (\d+)")
LATENCY_RE = re.compile(r"app_rx_st20p_stat\(\d+\), avrage latency (-?[\d.]+)ms")
RX_FIELDS_RE = re.compile(
    r"RX_VIDEO_SESSION\(\d+,\d+\): interlace first field (\d+) second field (\d+)"
)
RX_DMA_RE = re.compile(r"rv_init_dma\(\d+\), succ")


class SessionRxTxApp(RxTxApp):
    """``RxTxApp --session_api``. Each run must also have a good result of the senders.

    The receiver alone is not enough: MTL drops late frames, and the rate of the others
    is right. So a receiver says OK when a sender with a wrong clock drops its frames.
    """

    def _create_command_and_config(self):
        command, config = super()._create_command_and_config()
        return f"{command} --session_api", config

    def senders(self, session_type):
        """(frames sent, frames late) of each sender of *session_type*."""
        name = "anc" if session_type == "ancillary" else session_type
        return [
            (int(sent), int(late))
            for found, sent, late in SENDER_RE.findall(self.last_output or "")
            if found == name
        ]

    def rx_latencies_ms(self):
        """The mean time from media time to arrival, one for each statistics period."""
        return [float(ms) for ms in LATENCY_RE.findall(self.last_output or "")]

    def rx_fields(self):
        """How many first and second fields arrived. Both are 0 for progressive video."""
        fields = RX_FIELDS_RE.findall(self.last_output or "")
        return sum(int(first) for first, _ in fields), sum(int(f) for _, f in fields)

    def rx_uses_dma(self):
        return bool(RX_DMA_RE.search(self.last_output or ""))

    def _validate_single_session_type(self, session_type, output_lines):
        receivers_ok = super()._validate_single_session_type(session_type, output_lines)
        senders = self.senders(session_type)
        expected = sum(
            session["replicas"]
            for group in self.config["tx_sessions"]
            for session in group.get(session_type, [])
        )
        senders_ok = (
            self.last_return_code == 0
            and len(senders) == expected
            and all(sent for sent, _ in senders)
        )
        if not senders_ok:
            logger.error(
                f"TX {session_type}: exit code {self.last_return_code}, {expected} "
                f"senders expected, (sent, late) of those with a result: {senders}"
            )
        return receivers_ok and senders_ok


@pytest.fixture(params=["rxtxapp"])
def application(mtl_path):
    """In place of the fixture of the same name in the conftest.py of the suite."""
    return SessionRxTxApp(os.path.join(mtl_path, RXTXAPP_PATH))


class Loopback:
    """A program on one host, with a directory and a UDP port for one test."""

    PROGRAM = None

    def __init__(self, host, build):
        self.host = host
        self.build = build
        self.group = ip_pools.rx_multicast[0]
        self.udp_port = sh(
            host,
            "python3 -c 'import socket; s = socket.socket(type=socket.SOCK_DGRAM); "
            's.bind(("", 0)); print(s.getsockname()[1])\'',
        ).strip()

    def __enter__(self):
        self.dir = sh(self.host, "mktemp -d").strip()
        return self

    def __exit__(self, *_):
        sh(self.host, f"rm -rf {self.dir}")

    def start(self, args, **kwargs):
        return run(f"{self.PROGRAM} {args}", cwd=self.build, host=self.host, **kwargs)

    def make(self, args):
        """Run the program, which must succeed."""
        process = self.start(args)
        assert process.return_code == 0, process.stdout_text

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
        log = "it still runs" if receiver.running else receiver.stdout_text
        pytest.fail(f"The receiver did not open its socket: {log}")

    def transfer(self, rx, output, *senders):
        """Start the receiver *rx*, which writes *output*, and run *senders* one after
        the other. All must succeed."""
        receiver = self.start(rx, background=True)
        try:
            self._wait_for_socket(receiver, output)
            for sender in senders:
                self.make(sender)
            receiver.wait(timeout=60)
        finally:
            if receiver.running:
                receiver.kill(wait=None)
        assert receiver.return_code == 0, receiver.stdout_text


def media_params(info):
    """The stream parameters that an entry of media_files.py gives."""
    if "width" in info:
        return {
            "width": info["width"],
            "height": info["height"],
            "framerate": parse_fps_to_pformat(info["fps"]),
            "pixel_format": info["file_format"],
            "transport_format": info["format"],
        }
    if "fps" in info:
        return {"framerate": info["fps"]}
    return {"audio_format": info["format"]}


@pytest.fixture
def stream(
    application,
    hosts,
    host_dma_devices,
    mtl_path,
    media_file,
    output_files,
    setup_interfaces,
    test_config,
    test_time,
):
    """A function that sends media_file, receives it, and checks the result.

    Its keywords are the parameters of ``create_command()``. They replace what media_file
    and the test configuration give. With *integrity*, the receivers record. It returns
    the application, for more checks.
    """
    info, path = media_file
    host = next(iter(hosts.values()))

    def run(compliance=NO_COMPLIANCE, integrity=NO_INTEGRITY, **params):
        params = {
            "input_file": path,
            "test_time": test_time,
            **media_params(info),
            **params,
        }
        if "nic_port_list" not in params:
            params["nic_port_list"] = setup_interfaces.get_interfaces_list_single(
                test_config.get("interface_type", "VF")
            )
        # As app_factory does: a receiver on a NIC copies with the DMA device of the host.
        on_nic = not params["nic_port_list"][0].startswith("kernel:")
        application._default_dma_dev = host.dma_device if on_nic else None
        if integrity is not NO_INTEGRITY:
            params.setdefault("output_file", f"{path}.out")
        application.create_command(**params)
        for file in application.rx_output_files():
            output_files.register(file)
        application.execute_test(
            build=mtl_path,
            test_time=params["test_time"],
            host=host,
            compliance=compliance,
            integrity=integrity,
        )
        return application

    return run
