# SPDX-License-Identifier: BSD-3-Clause
# Copyright(c) 2026 Intel Corporation

"""Receive ST 2110-20 streams and process each frame on the GPU, as an application does.

gpu_perf sends color bars from one VF and receives them on another.  The GPU copies each
frame to its memory and runs a kernel on it.  The test needs each stream at its rate, and
it compares frames and results with the exact result of the CPU.

``one_port`` is a load for a host with one PF.  ``two_ports`` receives close to 200 Gb/s
on the two ports of a 2 x 100GbE NIC: the host needs what test_rx_two_ports.py needs.
"""

from __future__ import annotations

import logging
import time
from dataclasses import dataclass
from fractions import Fraction

import pytest
from conftest import get_host_mtl_path
from mtl_engine.cpu_layout import socket_layout
from mtl_engine.execute import (
    kill_stale_processes,
    log_fail,
    log_result_note,
    read_remote_log,
)
from mtl_engine.gpu_perf import GPU_PERF_DIR, GpuPerf, find_faults, read_result
from mtl_engine.media_files import pformat_to_exact_fps

logger = logging.getLogger(__name__)

SIZES = {"hd": (1920, 1080), "uhd": (3840, 2160), "8k": (7680, 4320)}
VF_QUEUES = 14  # of the 16 queue pairs of a VF, two are left for the system queues
START_TIME = 90  # a reference result of 8K frames, and the link
WARMUP = 5
ONE_PORT_CORES = {"rx_cores": 3, "tx_cores": 3}
LOG_DIR = "/tmp/mtl_rx_gpu"  # nosec B108
GATE = f"{LOG_DIR}/gate"


@dataclass(frozen=True)
class Load:
    work: str
    size: str
    one_port: int  # streams
    two_ports: int = 0  # 0: no such case
    check_each: int = 20  # frames


LOADS = {
    # Ingest for an application that works in RGB.
    "convert": Load("csc", "uhd", 2, 16),
    # An HDR program for an SDR channel.
    "hdr_to_sdr": Load("hdr2sdr", "uhd", 2, 16),
    # The same for a noisy camera: the kernel reads the neighbors of each pixel.
    "denoise": Load("denoise", "uhd", 2, 16),
    # Each stream is a tile of a 4 x 4 monitor wall.
    "multiviewer": Load("tile", "hd", 8, 68),
    # One stream: a session with a packet lcore copies with ordinary stores, which wait for
    # DRAM when the frames of two streams do not fit in the L3. The compare fills it too.
    "8k_hdr_to_sdr": Load("hdr2sdr", "8k", 1, check_each=150),
}


def _ports(host, count: int, streams: int) -> tuple[list[str], list[str]]:
    """The VFs that send and those that receive: with two ports, each port sends to the
    other one."""
    if count == 1:
        return [host.vfs[0]], [host.vfs[1]]
    pairs = -(-streams // (2 * VF_QUEUES))
    if not host.vfs_r:
        pytest.skip("needs a second PF in the topology")
    if min(len(host.vfs), len(host.vfs_r)) < 2 * pairs:
        pytest.skip(f"this load needs {2 * pairs} VFs on each port")
    tx, rx = [], []
    for i in range(0, 2 * pairs, 2):
        tx += [host.vfs[i], host.vfs_r[i]]
        rx += [host.vfs_r[i + 1], host.vfs[i + 1]]
    return tx, rx


def _start(host, build: str, name: str, cpus: str, args: str) -> GpuPerf:
    """Start gpu_perf; its log is LOG_DIR/name.log."""
    app = GpuPerf(GPU_PERF_DIR)
    app.start_process(
        f"taskset -c {cpus} {app.get_executable_path()} {args} > {LOG_DIR}/{name}.log 2>&1",
        build,
        0,
        host,
    )
    return app


def _wait_for(host, app: GpuPerf, name: str, text: str, timeout: int) -> bool:
    end = time.monotonic() + timeout
    while time.monotonic() < end:
        if any(text in line for line in read_remote_log(host, f"{LOG_DIR}/{name}.log")):
            return True
        if not app._process.running:
            return False
        time.sleep(1)
    return False


@pytest.mark.performance
@pytest.mark.rx_side
@pytest.mark.parametrize(
    "name,ports",
    [
        pytest.param(
            name, ports, id=f"{name}-{'one_port' if ports == 1 else 'two_ports'}"
        )
        for name, load in LOADS.items()
        for ports in (1, 2)
        if ports == 1 or load.two_ports
    ],
)
def test_rx_gpu(hosts, mtl_path, nic_port_list, test_time, name, ports):
    load = LOADS[name]
    host = list(hosts.values())[0]
    build = get_host_mtl_path(host, default=mtl_path)
    check = host.connection.execute_command(
        f"cd {build} && test -x {GPU_PERF_DIR}/gpu_perf || echo tool; "
        "grep -lsx 0x8086 /sys/class/drm/renderD*/device/vendor || echo gpu",
        shell=True,
    ).stdout.split()
    if "tool" in check:
        pytest.skip(f"{GPU_PERF_DIR}/gpu_perf is not built")
    if "gpu" in check:
        pytest.skip("no Intel GPU")

    streams = load.one_port if ports == 1 else load.two_ports
    tx_ports, rx_ports = _ports(host, ports, streams)
    tx_ips = [f"192.168.{100 + i // 2}.{10 + i % 2}" for i in range(len(tx_ports))]
    rx_ips = [f"192.168.{100 + i // 2}.{20 + i % 2}" for i in range(len(rx_ports))]
    width, height = SIZES[load.size]
    fps = float(Fraction(pformat_to_exact_fps("p59")))
    common = (
        f"--width {width} --height {height} --fps 59 --sessions {streams} --gate {GATE}"
    )

    def args(own, own_ips, peer_ips, lcores):
        return (
            f"--port {','.join(own)} --sip {','.join(own_ips)} --ip {','.join(peer_ips)} "
            f"--lcores {lcores} {common}"
        )

    layout = socket_layout(host, tx_ports[0], **(ONE_PORT_CORES if ports == 1 else {}))
    cpus = layout.app_cpus

    host.connection.execute_command(f"mkdir -p {LOG_DIR}; rm -f {GATE}", shell=True)
    kill_stale_processes(host, names=["gpu_perf"])
    kill_stale_processes(host)
    apps = []
    try:
        rx_args = args(rx_ports, rx_ips, tx_ips, layout.rx_lcores[ports == 1])
        if layout.away_node is not None and ports == 2:
            rx_args += f" --numa {layout.away_node}"
        rx = _start(
            host,
            build,
            "rx",
            cpus,
            f"{rx_args} --path copy --work {load.work} --check {load.check_each} "
            f"--seconds {test_time} --warmup {WARMUP} "
            f"--kernels {GPU_PERF_DIR}/kernels.spv",
        )
        apps.append(rx)
        # Each side waits for the MAC address of the other one. The sender sends no video
        # before the receiver makes the gate.
        limit = START_TIME + WARMUP + test_time
        tx_args = args(tx_ports, tx_ips, rx_ips, layout.tx_lcores)
        tx = _start(host, build, "tx", cpus, f"--tx {tx_args} --seconds {limit}")
        apps.append(tx)
        if not _wait_for(host, rx, "rx", "DONE", limit):
            log_fail(f"the receiver did not end; see {LOG_DIR}")
            return
    finally:
        for app in reversed(apps):
            app.stop_process()

    result = read_result(read_remote_log(host, f"{LOG_DIR}/rx.log"))
    if not result:
        log_fail("the receiver gave no result")
        return
    logger.info(f"gpu_perf: {result}")
    log_result_note(
        f"{result['gbps']:.1f} Gb/s of pixels, {result['fps_min']:.2f} fps, "
        f"kernel {result['gpu_kernel_ms']:.2f} ms, {result['checked']} frames compared"
    )
    faults = find_faults(result, fps)
    if faults:
        log_fail("; ".join(faults))
