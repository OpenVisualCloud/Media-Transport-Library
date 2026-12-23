# SPDX-License-Identifier: BSD-3-Clause
# Copyright(c) 2026 Intel Corporation

"""Receive close to the line rate of both ports of one NIC, in the loads of real
applications: 2 x 100GbE give 200 Gb/s on an E830 or on two E810.

The two PFs of the topology connect to one switch, in one VLAN.  A sender on each port
sends to a receiver on the other port, so the NIC sends and receives the full load.
The receiver is the measured side.  tests/acceptance/README.md has the host setup.
"""

from __future__ import annotations

import json
import logging
import re
import shlex
import time
from dataclasses import dataclass
from fractions import Fraction

import pytest
from conftest import get_host_mtl_path
from mtl_engine.const import RXTXAPP_PATH
from mtl_engine.cpu_layout import socket_layout
from mtl_engine.execute import (
    kill_stale_processes,
    log_fail,
    log_result_note,
    read_remote_log,
)
from mtl_engine.media_files import pformat_to_exact_fps
from mtl_engine.performance_monitoring import (
    monitor_dev_rate,
    monitor_rx_fps,
    rx_loss,
)
from mtl_engine.rxtxapp import RxTxApp

logger = logging.getLogger(__name__)

WIRE_FORMAT = "YUV422RFC4175PG2BE10"
SIZES = {"hd": (1920, 1080), "uhd": (3840, 2160), "8k": (7680, 4320)}
VF_QUEUES = 14  # of the 16 queue pairs of a VF, two are left for the system queues
SOURCE_FRAMES = 3
# The senders start within about 20 s, and the first and the last stat dump do not count.
MIN_TEST_TIME = 90
LOG_DIR = "/tmp/mtl_rx_two_ports"  # nosec B108


@dataclass(frozen=True)
class Load:
    """What each port receives, and what the application does with it."""

    streams: tuple[tuple[int, str], ...]
    output: str = WIRE_FORMAT
    redundant: bool = False  # ST 2022-7: each stream arrives on both ports
    near: bool = False  # receive on the NUMA node of the NIC
    checksum: bool = False  # check each frame; the hash, not the NIC, limits the rate


LOADS = {
    # The load of a production switcher or a recorder.
    "ingest": Load(((8, "uhd"), (2, "hd"))),
    # The same, but the application needs planar frames, for example for an encoder.
    "convert": Load(((8, "uhd"), (2, "hd")), output="YUV422PLANAR10LE"),
    "multiviewer": Load(((34, "hd"),)),
    # A packet core works beside the scheduler of an 8K stream.  Away from the node of the
    # NIC it is too slow for 43 Gb/s.
    "8k": Load(((2, "8k"), (2, "hd")), near=True),
    "redundant": Load(((8, "uhd"), (2, "hd")), redundant=True),
    "checksum": Load(((8, "uhd"), (2, "hd")), checksum=True),
}


def _sh(host, command: str) -> str:
    return host.connection.execute_command(command, shell=True).stdout or ""


def _source(size: str) -> str:
    return f"/dev/shm/mtl_rx_two_ports_{size}.yuv"  # nosec B108


def _configs(load: Load, ports: list[list[str]]) -> tuple[dict, dict]:
    """The sender and the receiver config.  *ports* holds the VFs of each port: of each
    pair, the first VF sends and the second receives."""
    pairs = -(-sum(n for n, _ in load.streams) // VF_QUEUES)
    if min(len(vfs) for vfs in ports) < 2 * pairs:
        pytest.skip(f"this load needs {2 * pairs} VFs on each port")
    legs = [(port, pair) for port in (0, 1) for pair in range(pairs)]

    def ip(role, port, pair):
        return f"192.168.{90 + pair}.{10 * (port + 1) + role}"

    def config(role):
        is_tx = role == 0
        entries = []
        for port, pair in legs[: pairs if load.redundant else None]:
            members = [port, 1 - port] if load.redundant else [port]
            sessions = []
            for i, (count, size) in enumerate(load.streams):
                width, height = SIZES[size]
                session = {
                    "replicas": count // pairs + (pair < count % pairs),
                    "start_port": 20000 + 100 * i,
                    "payload_type": 112,
                    "width": width,
                    "height": height,
                    "fps": "p59",
                    "device": "AUTO",
                    "pacing": "linear",
                    "packing": "BPM",
                    "transport_format": "YUV_422_10bit",
                    "display": False,
                }
                if is_tx:
                    session |= {"input_format": WIRE_FORMAT, "st20p_url": _source(size)}
                else:
                    session |= {"output_format": load.output, "measure_latency": True}
                if session["replicas"]:
                    sessions.append(session)
            entries.append(
                {
                    "interface": [m * pairs + pair for m in members],
                    "dip" if is_tx else "ip": [
                        ip(1 - role, 1 - m, pair) for m in members
                    ],
                    "st20p": sessions,
                }
            )
        result = {
            "interfaces": [
                {"name": ports[port][2 * pair + role], "ip": ip(role, port, pair)}
                for port, pair in legs
            ],
            "tx_sessions" if is_tx else "rx_sessions": entries,
        }
        if is_tx:
            result["sch_session_quota"] = 8  # two UHD streams on a scheduler
        return result

    return config(0), config(1)


def _start(host, build: str, name: str, config: dict, cpus: str, args: str) -> RxTxApp:
    """Start RxTxApp with its own threads on *cpus*; its log is LOG_DIR/name.log."""
    app = RxTxApp(RXTXAPP_PATH)
    path = f"{LOG_DIR}/{name}.json"
    _sh(host, f"printf %s {shlex.quote(json.dumps(config))} > {path}")
    app.start_process(
        f"taskset -c {cpus} {app.get_executable_path()} --config_file {path} "
        f"--disable_migrate {args} > {LOG_DIR}/{name}.log 2>&1",
        build,
        0,
        host,
    )
    return app


@pytest.mark.performance
@pytest.mark.rx_side
@pytest.mark.parametrize("name", LOADS)
def test_rx_two_ports(hosts, mtl_path, nic_port_list, test_time, name):
    load = LOADS[name]
    host = list(hosts.values())[0]
    if not host.vfs_r:
        pytest.skip("needs a second PF in the topology")
    build = get_host_mtl_path(host, default=mtl_path)
    layout = socket_layout(host, host.vfs[0])
    tx_config, rx_config = _configs(load, [host.vfs, host.vfs_r])
    seconds = max(test_time, MIN_TEST_TIME)
    streams = [size for n, size in load.streams for _ in range(n)]
    sessions = len(streams) * (1 if load.redundant else 2)

    _sh(host, f"mkdir -p {LOG_DIR}")
    for size in set(streams):
        width, height = SIZES[size]
        length = width * height * 5 // 2 * SOURCE_FRAMES
        _sh(
            host,
            f"[ $(stat -c %s {_source(size)} 2>/dev/null || echo 0) = {length} ] || "
            f"head -c {length} /dev/urandom > {_source(size)}",
        )

    rx_args = f"--lcores {layout.rx_lcores[load.near]} --test_time {seconds}"
    if layout.away_node is not None and not load.near:
        rx_args += f" --force_rx_video_numa {layout.away_node}"
    # The frames are filled once: a copy of each frame would load the memory of the host,
    # which the receiver needs, as no real sender on another host does.
    tx_args = f"--lcores {layout.tx_lcores} --test_time {seconds + 20} --tx_copy_once"
    if len(streams) > VF_QUEUES:
        # the E830 takes 2 s for each queue to set its rate limit
        tx_args += " --pacing_way tsc"
    if load.checksum:
        rx_args += " --video_sha_check"
        tx_args += " --video_sha_check"

    kill_stale_processes(host)
    apps = [_start(host, build, "rx", rx_config, layout.app_cpus, rx_args)]
    try:
        time.sleep(1)
        apps.append(_start(host, build, "tx", tx_config, layout.app_cpus, tx_args))
        try:
            apps[0]._process.wait(timeout=seconds + 60)
        except Exception as e:
            log_fail(f"the receiver did not end: {e}")
    finally:
        for app in reversed(apps):
            app.stop_process()

    lines = read_remote_log(host, f"{LOG_DIR}/rx.log")
    fps = float(Fraction(pformat_to_exact_fps("p59")))
    ok, count, details = monitor_rx_fps(lines, fps, sessions)
    window = details["window"]
    if not window:
        log_fail(f"no steady receive: {details['window_reject_reason']}")
        return
    incomplete, lost, dropped = rx_loss(lines, window)
    rates = monitor_dev_rate(lines, window)["rx_rate_history"]
    rate = sum(rates) / len(window) / 1000
    needed = sum(SIZES[s][0] * SIZES[s][1] * 20 * fps for s in streams) * 2 / 1e9
    log_result_note(
        f"{rate:.1f} Gb/s, {count}/{sessions} streams at rate, "
        f"{incomplete} incomplete frames, {lost} lost packets in {len(window)}0 s, "
        f"{dropped} of them dropped by the NIC"
    )

    if load.checksum:
        errors = sum("sha check fail" in line for line in lines)
        if any("invalid user meta size" in line for line in lines):
            log_fail("a frame came without the checksum of the sender")
        if errors:
            log_fail(f"{errors} frames do not match the checksum of the sender")
        # each frame that RxTxApp counts here passed through the check
        checked = sum(
            int(m.group(1))
            for m in re.finditer(r"(\d+) frame received", "\n".join(lines))
        )
        logger.info(f"{checked} frames checked")
        if checked < sessions * fps * seconds / 2:
            log_fail(f"only {checked} frames checked")
        return

    if not ok:
        log_fail(f"only {count} of {sessions} streams at {fps:.2f} fps")
    if incomplete or lost:
        log_fail(
            f"{incomplete} incomplete frames, {lost} lost packets: the NIC dropped "
            f"{dropped}, the network lost the others"
        )
    if rate < needed:
        log_fail(f"{rate:.1f} Gb/s received, the pixels alone need {needed:.1f} Gb/s")
