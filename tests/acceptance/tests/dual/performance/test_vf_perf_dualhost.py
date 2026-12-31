# SPDX-License-Identifier: BSD-3-Clause
# Copyright(c) 2026 Intel Corporation

"""VF dual-host performance tests: does MTL carry the load of its goal (goals.yaml)?"""

from __future__ import annotations

import json
import logging
import math
import os
import re
import signal
import statistics
import time
import traceback
from fractions import Fraction
from functools import partial
from pathlib import Path

import pytest
import yaml
from common.nicctl import ensure_vfio_bound, reset_vfio_bindings
from conftest import get_host_mtl_path, is_host_sut
from mfd_common_libs.log_levels import TEST_PASS
from mtl_engine import ip_pools, perf_ramp
from mtl_engine.const import PERF_LOG_FOLDER, RXTXAPP_EXE, RXTXAPP_PATH
from mtl_engine.dma import setup_host_dma_all
from mtl_engine.execute import (
    MTL_APP_NAMES,
    kill_stale_processes,
    read_remote_log,
    run,
    sh,
)
from mtl_engine.integrity import calculate_yuv_frame_size
from mtl_engine.media_files import pformat_to_exact_fps, yuv_files_422rfc10
from mtl_engine.perf_compare import Comparison
from mtl_engine.performance_monitoring import (
    FPS_MIN_STEADY_SAMPLES,
    HUGEPAGE_FALLBACK_MARKER,
    NETWORK_LOSS,
    companion_window,
    data_cores,
    display_session_results,
    format_cpus,
    loop_time,
    monitor_dev_rate,
    monitor_rx_fps,
    monitor_rx_frames_simple,
    monitor_rx_throughput,
    monitor_tx_fps,
    monitor_tx_frames,
    monitor_tx_throughput,
    network_losses,
    parse_cpus,
    port_rates,
    sent_at_rate,
    tx_vrx,
)
from mtl_engine.rxtxapp import RxTxApp, config_file, multicast_groups, stream_groups
from mtl_engine.wire_compliance import (
    CAPTURE_PPS,
    CAPTURE_WALL_S,
    PHC_WAIT_S,
    EbuServer,
    WireCapture,
    compliant,
    frame_packets,
    summary,
)

logger = logging.getLogger(__name__)

# RxTxApp's process names, before and after DPDK renames its main thread.
RXTXAPP_COMMS = "|".join(n for n in MTL_APP_NAMES if n.startswith("RxTxApp"))

MAX_DROP_PCT = 0.10  # Trimmed mean: drop worst 10% of FPS samples per session

# MTL's stat dump period (MT_STAT_INTERVAL_S_DEFAULT).
STAT_DUMP_S = 10

GOALS = yaml.safe_load(Path(__file__).with_name("goals.yaml").read_text())

# The most runs of one load.  Not every failure says something about the SUT: on a shared
# switch, other runners' traffic fills its port (doc/development/ci_runner_setup.md).  Such
# a run is repeated.
MAX_RUNS = 3
NETWORK_LOSS_WAIT = 60  # Seconds before a run that repeats a loss in the network

# What MTL logs when the SUT itself dropped: the NIC (DEV status, printed in
# any stat period with a non-zero error counter), the frame buffer pool, and the
# pipeline.  Not its OFO-window drops: with DMA, runs that pass log them too.
SUT_DROP_MARKERS = (
    "Status: rx_hw_dropped_packets",
    "framebuff pool empty",
    "busy drop frame",
)
# MTL's count of the packets its incomplete frames missed, when not zero
# ("missed" up to v26.01).
MISSED_PKTS = re.compile(r"(?:unrecovered|missed): [1-9]")

# Exit codes that mean the app died, or did not start, rather than finished.  RxTxApp
# exits with the error that it got, modulo 256: 244 is -ENOMEM, which it returns when
# mtl_init() fails, also on a link that is down, and 251 is -EIO, of a session that it
# cannot create or of mtl_start().
CRASH_EXIT_CODES = (134, 137, 139, 244, 251)  # SIGABRT, SIGKILL, SIGSEGV, ENOMEM, EIO

# ── Scheduler session quotas ──
# Controls how many sessions the library places on each scheduler (lcore).
# Higher quota = fewer cores (denser packing), but risks overloading a core.
# The unit is one 1080p59 stream's bandwidth (args.c ST_ARG_SCH_SESSION_QUOTA),
# and a *redundant* session charges one unit per port -- st_rx_video_api.c
# does `quota_mbs *= ops->num_port` outside the user-quota guard -- so a
# redundant session costs 2.  The library silently ignores a quota >= 100.
#
# Single core: must exceed the whole run's charge, or the library opens a second
# scheduler and the result is no longer a single-core measurement.  At 60 a
# redundant case split in two above 30 sessions; 99 covers 49 of them, and a run
# that splits anyway fails.
SCH_SESSION_QUOTA_SINGLE_CORE = 99
# The highest quota RxTxApp takes (args.c).
SCH_SESSION_QUOTA_MAX = 99
# The sessions that one scheduler takes (ST_SCH_MAX_TX_VIDEO_SESSIONS, st_header.h).
SCH_SESSIONS_MAX = 60
# Above this, an RX session without DMA polls a packet lcore besides its scheduler
# (ST_RX_VIDEO_PKT_LCORE_MBPS, lib/src/st2110/st_header.h).
RX_PKT_LCORE_MBS = 40_000

# The companion only has to keep up.
COMPANION_SCH_QUOTA = 16

# The load of a comparison of two builds, as a part of the goal of the case. Below the goal,
# so that a slower build still keeps its rate and shows the time that it needs.
COMPARE_SHARE = 0.9

# RxTxApp gives every TX session its own hugepage copy of the source file, and
# falls back to a plain mmap() of it -- a different memory path -- for whichever
# sessions no longer fit.  It says so once, via warn(), and runs anyway, so a
# run on a full-length asset silently measures two populations at once.  The
# perf cases therefore use 24-frame prefixes of the assets the rest of the suite
# uses, named "<asset>_24frames.yuv".
#
# 24 is one number for all three resolutions, not a coincidence: at the
# bandwidth ceiling the session count is inversely proportional to frame size,
# so worst-case demand is frames * line_rate / (8 * lowest_fps_of_the_cases) =
# frames * 500 MB at 100 Gbps, independent of resolution.  Against the ~15 GiB a
# runner has left for sources after MTL's own arena, that leaves every
# resolution's memory ceiling above its capacity ceiling -- 132 sessions against
# 36 on a 100 Gbps link at 1080p59 -- which is what makes a *passing* run wholly
# hugepage-backed.  _has_hugepage_source_fallback() also checks for the fallback
# directly.  The ramp also fills a second port: 72 sessions at 1080p59, and it
# ends at the fallback.  Revisit if a port goes above 100 Gbps, 25 fps stops being the
# cheapest case, or hugepages shrink.
PERF_SOURCE_FRAMES = 24

CRASH_RECOVERY_WAIT = 30  # Seconds to wait after VF reset for link recovery


def _get_tx_rx_hosts(hosts: dict, direction: str):
    """Return (tx_host, rx_host) with SUT running the measured side."""
    host_list = list(hosts.values())
    if len(host_list) < 2:
        pytest.skip("Dual-host test requires at least 2 hosts")

    sut = next((h for h in host_list if is_host_sut(h)), None)
    client = next((h for h in host_list if not is_host_sut(h)), None)
    if not (sut and client):
        sut, client = host_list[0], host_list[1]

    if direction == "tx":
        tx_host, rx_host = sut, client
    else:
        tx_host, rx_host = client, sut

    logger.info(
        f"Host assignment: SUT={sut.name} → measured {direction.upper()} | "
        f"TX={tx_host.name}, RX={rx_host.name}"
    )
    return tx_host, rx_host


def _check_perf_source_size(tx_host, media_file_path: str, media_config: dict) -> None:
    """Fail unless the staged source is PERF_SOURCE_FRAMES frames long.

    Staging a full-length asset by mistake does not fail the run -- it puts most
    sessions on RxTxApp's mmap fallback and publishes a number anyway, so the
    size is worth checking rather than assuming.  The name is checked too: it is
    what ties PERF_SOURCE_FRAMES to the assets media_files.py asks for, so
    raising the constant without provisioning new prefixes cannot pass quietly.
    """
    suffix = f"_{PERF_SOURCE_FRAMES}frames.yuv"
    if not media_file_path.endswith(suffix):
        pytest.fail(
            f"{media_file_path} is not a {PERF_SOURCE_FRAMES}-frame prefix; the "
            f"perf cases need an asset named *{suffix}"
        )

    frame_bytes = calculate_yuv_frame_size(
        media_config["width"], media_config["height"], media_config["file_format"]
    )
    result = tx_host.connection.execute_command(
        f"stat -c %s {media_file_path}", expected_return_codes=None
    )
    staged = (result.stdout or "").strip()
    if result.return_code != 0 or not staged.isdigit():
        pytest.fail(
            f"cannot size {media_file_path} on {tx_host.name}: stat exited "
            f"{result.return_code} saying {staged!r}"
        )

    staged = int(staged)
    if staged != PERF_SOURCE_FRAMES * frame_bytes:
        pytest.fail(
            f"{media_file_path} holds {staged / frame_bytes:.1f} frames "
            f"({staged} B); the case needs {PERF_SOURCE_FRAMES} "
            f"({PERF_SOURCE_FRAMES * frame_bytes} B)"
        )


def _has_hugepage_source_fallback(tx_lines) -> bool:
    """True if any TX session read its source through the mmap() fallback.

    PERF_SOURCE_FRAMES keeps the file small enough that this should not happen,
    but the pool is shared with MTL's own arena, which grows with the session
    count, and nothing in CI provisions the pool for this leg.  The app's own
    report is the one signal that covers every cause.
    """
    return any(HUGEPAGE_FALLBACK_MARKER in line for line in tx_lines)


def _wire_balance(tx_host, tx_vfs, rx_host, rx_vfs) -> list[int] | None:
    """Return, per leg, the packets the TX port sent minus those the RX port got.

    Both are the MAC's own unicast counters on the PF behind each VF, and a
    clean path delivers every packet, so the change across an iteration is
    what the network lost on that leg.  None if a counter cannot be read (a NIC
    without ice's .nic statistics, or the host not answering).
    """
    counts = []
    for host, vfs, counter in (
        (tx_host, tx_vfs, "tx_unicast.nic"),
        (rx_host, rx_vfs, "rx_unicast.nic"),
    ):
        try:
            result = host.connection.execute_command(
                "; ".join(
                    f"ethtool -S $(ls /sys/bus/pci/devices/{vf}/physfn/net) | "
                    f"awk '$1 == \"{counter}:\" {{print $2}}'"
                    for vf in vfs
                ),
                shell=True,
                timeout=20,
                expected_return_codes=None,
            )
            values = (result.stdout or "").split()
        except Exception as e:
            logger.warning(f"{host.name}: cannot read {counter}: {e}")
            return None
        if len(values) != len(vfs) or not all(v.isdigit() for v in values):
            logger.warning(f"{host.name}: no {counter} for {vfs}: {values}")
            return None
        counts.append([int(v) for v in values])

    sent, received = counts
    return [s - r for s, r in zip(sent, received)]


def _no_dma_channel(lines: list[str], sessions: int) -> bool:
    """Whether none of the *sessions* of the RX app of *lines* got a DMA channel: MTL
    then copies with the CPU, and the run is no result with DMA."""
    return sum("can not request dma dev" in line for line in lines) >= sessions


def _quota_mbs(width: int, height: int, fps: int, ports: int = 1) -> int:
    """What one 4:2:2 10-bit session charges a scheduler, in Mb/s, as MTL works it
    out: st20_get_bandwidth_bps() in whole Mb/s, times its ports.  Integer
    division where MTL's is, so that a quota of _quota_for_sessions() admits what
    MTL admits: 1080p59 charges 2589, a quota unit, and 2160p59 10357, not 4 units.
    """
    rate = Fraction(pformat_to_exact_fps(fps))
    traffic = width * height * 8 * 5 // 2 * rate.numerator // rate.denominator
    return int(traffic / (1080 / 1125)) // 10**6 * ports


def _quota_for_sessions(per_sch: int, media_config: dict, fps: int, ports: int) -> int:
    """The scheduler quota that admits *per_sch* sessions of *media_config* each."""
    charge = _quota_mbs(media_config["width"], media_config["height"], fps, ports)
    return -(-per_sch * charge // _quota_mbs(1920, 1080, 59))


def _is_crash_code(return_code: int) -> bool:
    """Return True if *return_code* means the app died rather than exited.

    A negative code is a signal reported by the process runner.
    """
    return return_code < 0 or return_code in CRASH_EXIT_CODES


def _is_crash(detail: str) -> bool:
    """Return True if the detail indicates a crash requiring VF FLR."""
    crash_markers = tuple(f"exit code {code}" for code in CRASH_EXIT_CODES) + (
        "exit code -",
        "companion",
        "exited early",
    )
    return any(marker in detail for marker in crash_markers)


def _app_kwargs(
    direction: str,
    num_sessions: int,
    cores: int,
    fps: int,
    media_config: dict,
    media_file_path: str,
    tx_ports: tuple[str, str | None],
    rx_ports: tuple[str, str | None],
    redundant: bool,
    single_core: bool,
) -> tuple[dict, dict]:
    """The parameters of the measured app and of its companion, without their time and
    their DMA. *tx_ports* and *rx_ports*: the VF on port 0, and on port 1."""
    # ── Session parameters ──
    base_kwargs = {
        "session_type": "st20p",
        "test_mode": "unicast",
        "transport_format": media_config["format"],
        "pixel_format": media_config["file_format"],
        "width": media_config["width"],
        "height": media_config["height"],
        "framerate": f"p{fps}",
        "port": 5004,
        "payload_type": 96,
        "pacing": "narrow",
        "packing": "GPM",
        "replicas": num_sessions,
        "rx_queues_cnt": 64,
        "source_ip": ip_pools.tx[0],
        "destination_ip": ip_pools.rx[0],
    }

    # ── SUT scheduler settings (applied only to measured app) ──
    sut_extra_kwargs: dict = {}
    # Disable runtime session migration for all modes.  The admin thread
    # monitors scheduler CPU-busy% and migrates sessions to new schedulers,
    # which spins up extra cores beyond what initial placement requires.
    # With explicit quotas the initial round-robin distribution is already
    # optimal, so migration only wastes cores.
    sut_extra_kwargs["disable_migrate"] = True

    if single_core:
        sut_extra_kwargs["sch_session_quota"] = SCH_SESSION_QUOTA_SINGLE_CORE
    else:
        # Multi-core: dedicate a lcore to CNI/PTP system tasks so sch0
        # data sessions are not starved by admin-thread tasklets.
        sut_extra_kwargs["dedicated_sys_lcore"] = True
        sut_extra_kwargs["sch_session_quota"] = min(
            SCH_SESSION_QUOTA_MAX,
            _quota_for_sessions(
                math.ceil(num_sessions / cores),
                media_config,
                fps,
                2 if redundant else 1,
            ),
        )

    # ── Companion scheduler settings ──
    # The companion just needs to keep up — it is not the measured side.
    companion_extra_kwargs: dict = {}
    companion_extra_kwargs["sch_session_quota"] = COMPANION_SCH_QUOTA
    companion_extra_kwargs["dedicated_sys_lcore"] = True
    # Same reason as the measured side: a migrating companion changes its own
    # core count mid-run, so the far end of the link is not the same load in
    # every run.
    companion_extra_kwargs["disable_migrate"] = True

    def side_kwargs(side: str) -> dict:
        """The ports of the TX or the RX app, and the file that TX sends."""
        vf, vf_r = tx_ports if side == "tx" else rx_ports
        kwargs = {"direction": side, "nic_port": vf}
        if side == "tx":
            kwargs["input_file"] = media_file_path
        if redundant:
            kwargs |= {
                "redundant": True,
                "nic_port_r": vf_r,
                "source_ip_r": ip_pools.tx_r[0],
                "destination_ip_r": ip_pools.rx_r[0],
            }
        return kwargs

    companion = {
        **base_kwargs,
        **companion_extra_kwargs,
        **side_kwargs("rx" if direction == "tx" else "tx"),
    }
    # TX companion doesn't need many RX queues — free VF queue capacity.
    if companion["direction"] == "tx":
        del companion["rx_queues_cnt"]
    return {**base_kwargs, **sut_extra_kwargs, **side_kwargs(direction)}, companion


def _port_plan(hosts: dict, media: dict, fps: int, redundant: bool):
    """The VFs of each side of *hosts* on the first two ports, and how many sessions each
    port takes on both sides: one number when the first port fills the card, and for a
    redundant session, which needs both ports."""
    vfs = {
        side: [host.vfs[0], *(getattr(host, "vfs_r", None) or [])[:1]]
        for side, host in hosts.items()
    }
    count = min(map(len, vfs.values()))
    charge = _quota_mbs(media["width"], media["height"], fps)
    ports = [
        min(both)
        for both in zip(
            *(
                perf_ramp.capacity(
                    perf_ramp.read_ports(hosts[side], vfs[side][:count]),
                    charge,
                    redundant,
                )
                for side in ("tx", "rx")
            )
        )
    ]
    if len(ports) > 1 and not ports[1]:
        ports = ports[:1]
    return vfs, ports


def _use_ports(
    config: dict, side: str, sessions: int, ports: list[int], vfs: list[str]
) -> None:
    """Spread the *sessions* of *config* over *ports*: perf_ramp.spread()."""
    second = {}
    if len(ports) > 1:
        own, peer = (
            (ip_pools.tx_r, ip_pools.rx_r)
            if side == "tx"
            else (ip_pools.rx_r, ip_pools.tx_r)
        )
        second = {
            **config["interfaces"][0],
            "name": vfs[1],
            "ip": own[0],
            "peer": peer[0],
        }
    perf_ramp.spread(config, side, sessions, ports, second)


def _run_iteration(
    direction: str,
    num_sessions: int,
    fps: int,
    media_config: dict,
    media_file_path: str,
    tx_host,
    rx_host,
    build_tx: str,
    build_rx: str,
    tx_vf: str,
    rx_vf: str,
    tx_vf_r: str | None,
    rx_vf_r: str | None,
    redundant: bool,
    single_core: bool,
    use_dma: bool,
    dma_device: str | None,
    dma_label: str,
    test_time: int,
    cores: int = 1,
    sut_app_args: str | None = None,
    multicast: int = 0,
    runner=run,
) -> dict:
    """Run one iteration: start companion, run measured app, validate FPS.

    Args:
        cores: The most schedulers that the sessions of the SUT may use.
        sut_app_args: Extra RxTxApp arguments for the measured app.
        multicast: If set, both apps send or receive multicast, this many
            sessions to a group (rxtxapp.multicast_groups()).
        runner: Runs the measured app as execute.run() does, by default with it.

    Returns:
        "passed", "detail" and, for a failure, "decided_by": "MTL", or who else decided
        it, so that the run says nothing about the SUT. A run that got to its end also
        has "cores_used", "loop_ns" (loop_time()), "mbps" (the rate of a port of the
        SUT), "command" and "config".
    """
    is_tx = direction == "tx"
    measured_host = tx_host if is_tx else rx_host
    companion_host = rx_host if is_tx else tx_host
    build_measured = build_tx if is_tx else build_rx
    build_companion = build_rx if is_tx else build_tx

    sut_kwargs, companion_kwargs = _app_kwargs(
        direction,
        num_sessions,
        cores,
        fps,
        media_config,
        media_file_path,
        (tx_vf, tx_vf_r),
        (rx_vf, rx_vf_r),
        redundant,
        single_core,
    )
    companion_dir = companion_kwargs["direction"]

    # A load above the line rate of the first port also uses the second one.
    vfs, ports = {}, []
    try:
        vfs, ports = _port_plan(
            {"tx": tx_host, "rx": rx_host}, media_config, fps, redundant
        )
    except Exception as e:
        return {
            "passed": False,
            "decided_by": "host",
            "detail": f"the line rate of the ports is not known: {e}",
        }
    if ports and num_sessions > sum(ports):
        return {
            "passed": False,
            "decided_by": "host",
            "detail": f"the ports take only {sum(ports)} sessions",
        }
    two_ports = len(ports) > 1 and num_sessions > ports[0]

    def use_ports(config: dict, side: str) -> None:
        if two_ports:
            load = [ports[0], num_sessions - ports[0]]
            _use_ports(config, side, num_sessions, load, vfs[side])

    # ── Companion app ──
    companion_app = RxTxApp(RXTXAPP_PATH)
    # E830 HW rate-limiter takes ~2 s per TX queue; with many sessions
    # the measured TX app runs much longer than test_time alone.
    rl_overhead = num_sessions * 3 if is_tx else 0
    companion_kwargs["test_time"] = test_time + 10 + rl_overhead
    companion_app.create_command(**companion_kwargs)
    use_ports(companion_app.config, companion_dir)
    if multicast:
        multicast_groups(companion_app.config, companion_dir, multicast)
    companion_app.prepare_execution(build=build_companion, host=companion_host)

    # For RX tests, set companion TX's destination MAC to the RX VF's MAC
    # so the companion TX does not need ARP resolution.
    if not is_tx:
        try:
            mac_result = rx_host.connection.execute_command(
                f"cat /sys/bus/pci/devices/{rx_vf}/net/*/address "
                f"2>/dev/null || echo ''",
                shell=True,
            )
            rx_mac = (mac_result.stdout or "").strip()
            if rx_mac:
                companion_app.command += f" --p_tx_dst_mac {rx_mac}"
                logger.info(f"Using RX VF MAC: {rx_mac} for companion TX")
        except Exception as e:
            logger.warning(f"Could not get RX VF MAC, relying on ARP: {e}")

    r_tag = "_redundant" if redundant else ""
    c_tag = "_sc" if single_core else "_mc"
    d_tag = "_dma" if use_dma else ""
    companion_log = (
        f"{build_companion}/tests/acceptance/logs/performance/"
        f"{direction}{r_tag}{c_tag}_fps{fps}_{num_sessions}s{d_tag}"
        f"_{companion_dir}_companion.log"
    )

    # A TX verdict is taken at the sender, so only RX depends on delivery.
    tx_vfs = [tx_vf] + ([tx_vf_r] if redundant else [])
    rx_vfs = [rx_vf] + ([rx_vf_r] if redundant else [])
    if two_ports:
        tx_vfs, rx_vfs = vfs["tx"], vfs["rx"]
    balance = None if is_tx else _wire_balance(tx_host, tx_vfs, rx_host, rx_vfs)

    companion_process = companion_host.connection.start_process(
        f"mkdir -p $(dirname {companion_log}) && "
        f"{companion_app.command} > {companion_log} 2>&1",
        cwd=build_companion,
        shell=True,
    )
    # Track on the app object so companion_app.stop_process() can manage it
    companion_app._process = companion_process
    companion_app._host = companion_host
    time.sleep(10)

    # Verify companion is still running before starting measured app.
    # The SSH process wrapper may not reliably expose a 'running' attribute,
    # so we also check the companion log for early-exit error signatures.
    companion_alive = True
    if hasattr(companion_process, "running") and not companion_process.running:
        companion_alive = False

    if companion_alive:
        # Double-check: look for fatal errors anywhere in the companion log.
        # MTL init can produce hundreds of lines before the actual error
        # (e.g. missing media file), so scanning only the first N lines
        # is not sufficient.
        log_snippet = read_remote_log(companion_host, companion_log)
        for line in log_snippet:
            if "open fail" in line or "open_source fail" in line:
                companion_alive = False
                break

    if not companion_alive:
        log_snippet = read_remote_log(companion_host, companion_log)
        for line in log_snippet[-20:]:
            logger.error(f"companion {companion_dir.upper()}: {line}")
        companion_app.stop_process()
        return {
            "passed": False,
            "decided_by": "companion",
            "detail": f"companion {companion_dir} exited early",
        }

    try:
        # ── Build measured app ──
        measured_app = RxTxApp(RXTXAPP_PATH)
        measured_kwargs = {**sut_kwargs, "test_time": test_time}

        # DMA offloads memory copies on the RX side only.
        if use_dma and dma_device and not is_tx:
            measured_kwargs["dma_dev"] = dma_device

        measured_app.create_command(**measured_kwargs)
        use_ports(measured_app.config, direction)
        if multicast:
            multicast_groups(measured_app.config, direction, multicast)
        measured_app.prepare_execution(build=build_measured, host=measured_host)
        if sut_app_args:
            measured_app.command += f" {sut_app_args}"

        # ── Run measured app ──
        try:
            result = runner(
                measured_app.command,
                cwd=build_measured,
                timeout=test_time + 60 + rl_overhead,
                testcmd=True,
                host=measured_host,
            )
        except Exception as e:
            logger.error(f"Measured process failed: {e}")
            kill_stale_processes(tx_host, rx_host)
            return {
                "passed": False,
                "decided_by": "MTL",
                "detail": f"process timeout: {' '.join(str(e).split())}",
            }

        # ── Log the measured app's output ──
        # Unfiltered on purpose: the port drop counters, DEV rate lines and
        # queue/mempool diagnostics are what attribute a capacity ceiling to a
        # cause, and a keyword filter dropped exactly those while keeping the
        # fps dumps, leaving a ceiling visible but unexplainable.
        if result.stdout_text:
            for line in result.stdout_text.splitlines():
                logger.info(f"{direction.upper()}: {line}")

        # ── Analyze FPS ──
        stdout_lines = result.stdout_text.splitlines() if result.stdout_text else []

        # Not every non-zero exit invalidates the run: the app also exits
        # non-zero on a late teardown error, after a whole good measurement.
        # Keep the data and classify the code below -- a crash is vetoed there.
        if result.return_code != 0:
            logger.warning(f"Measured app exited with code {result.return_code}")

        losses = None
        if balance is not None:
            # Stopped first: reads taken while packets are in flight disagree.
            companion_app.stop_process()
            after = _wire_balance(tx_host, tx_vfs, rx_host, rx_vfs)
            if after is not None:
                losses = [a - b for a, b in zip(after, balance)]

        time.sleep(5)
        companion_lines = read_remote_log(companion_host, companion_log)
        # The companion's log lives on the other host, which no artifact
        # collects.  Deciding whether a receive ceiling is the receiver or the
        # sender needs the sender's own rate line, so mirror it into this log.
        for line in companion_lines:
            logger.info(f"companion {companion_dir.upper()}: {line}")

        # The rate the sessions are paced at: p59 is 60000/1001, not 59.
        paced_fps = float(Fraction(pformat_to_exact_fps(fps)))
        sent = {}
        if is_tx:
            success, count, fps_details = monitor_tx_fps(
                stdout_lines, paced_fps, num_sessions, max_drop_pct=MAX_DROP_PCT
            )
            vrx_window = fps_details["window"]
        else:
            sender = monitor_tx_fps(
                companion_lines, paced_fps, num_sessions, max_drop_pct=MAX_DROP_PCT
            )[2]
            vrx_window = sender["window"]
            sent = sent_at_rate(sender)
            success, count, fps_details = monitor_rx_fps(
                stdout_lines,
                paced_fps,
                num_sessions,
                max_drop_pct=MAX_DROP_PCT,
                sent=sent,
            )

        # Frame counts & throughput (TX/RX line assignment)
        tx_lines = stdout_lines if is_tx else companion_lines
        rx_lines = companion_lines if is_tx else stdout_lines
        tx_frames = monitor_tx_frames(tx_lines)
        rx_frames = monitor_rx_frames_simple(rx_lines)
        m_tp_fn = monitor_tx_throughput if is_tx else monitor_rx_throughput
        c_tp_fn = monitor_rx_throughput if is_tx else monitor_tx_throughput
        # The rates come from steady traffic only: for the measured app, the same
        # dumps as its FPS verdict; for the companion, its own steady dumps.
        m_window = fps_details["window"]
        c_window = companion_window(companion_lines, companion_dir)
        m_throughput = m_tp_fn(stdout_lines, m_window)
        c_throughput = c_tp_fn(companion_lines, c_window)

        m_dev_rate = monitor_dev_rate(stdout_lines, m_window)
        c_dev_rate = monitor_dev_rate(companion_lines, c_window)

        # ── Display results ──
        logger.info("=" * 70)
        logger.info(f"COMMAND: {measured_app.command}")
        if hasattr(measured_app, "config") and measured_app.config:
            logger.info("MEASURED APP CONFIG:")
            for cfg_line in json.dumps(measured_app.config, indent=2).splitlines():
                logger.info(cfg_line)
            logger.info("=" * 70)
        logger.info("=" * 70)
        system_sch = None if single_core else 0
        lcores = data_cores(stdout_lines, m_window, system_sch)
        logger.info(f"Data lcores: {sorted(lcores.values())}")
        # Packet lcores come on top of the schedulers that the quota limits.
        schedulers = sum(isinstance(sch, int) for sch in lcores)
        if success and not lcores:
            logger.warning("No scheduler line in the dumps judged: cores not counted")

        display_session_results(
            direction.upper(),
            dma_label,
            num_sessions,
            paced_fps,
            fps_details,
            tx_frames,
            rx_frames,
            throughput_details=m_throughput,
            dev_rate=m_dev_rate,
            companion_throughput_details=c_throughput,
            companion_dev_rate=c_dev_rate,
        )

        detail = f"{count}/{num_sessions} sessions at {paced_fps:.2f} fps"
        if fps_details["sender_ramp_sessions"]:
            detail += (
                f", {len(fps_details['sender_ramp_sessions'])} kept up with a "
                "ramping sender"
            )
        # MTL flags a frame when one of its packets may have left the sender later
        # than ST 2110-21 allows (the VRX model, section 6.6.2).  A run with a
        # flagged frame is not a valid result:
        # - a TX run fails;
        # - an RX run says nothing about the receiver: its sender broke the model.
        decided_by = "" if success else "MTL"
        frames, late, flagged, worst = tx_vrx(tx_lines, vrx_window)
        if frames or late:
            detail += (
                f", {'' if is_tx else 'sender '}VRX may break: {frames} frames"
                f"{' over 2 ports' if redundant else ''} in {flagged} sessions, up to "
                f"{worst:.0f} us past the target, {late} started late"
            )
            success, decided_by = False, "MTL" if is_tx else "sender"
        if success and schedulers > cores:
            success, decided_by = False, "MTL"
            detail += f", spread over {schedulers} cores in place of {cores}"
        if _has_hugepage_source_fallback(tx_lines):
            # Part of this iteration's TX read its source through mmap() instead
            # of hugepages, so the number would average two memory paths.
            detail += ", hugepage source fallback"
            success, decided_by = False, "host"
        if use_dma and not is_tx and _no_dma_channel(stdout_lines, num_sessions):
            detail += ", no session got a DMA channel"
            success, decided_by = False, "host"
        if result.return_code != 0:
            # Keep the code in the detail so _is_crash still schedules a VF FLR
            # before the next iteration.
            detail += f", exit code {result.return_code}"
            if _is_crash_code(result.return_code):
                # The dumps stop wherever the process did, so the steady window
                # closes at the crash and can still read as full rate.  A run
                # that died did not carry the load.
                success, decided_by = False, "MTL"
        # The network alone caused the failure when all of these are true:
        # - every leg lost packets, and the SUT's frames missed some (ST 2022-7
        #   recovers a packet that only one leg lost); when each port has sessions of
        #   its own, one port is enough;
        # - the companion ramped every session up to the bar;
        # - the SUT logged no drop at its NIC or in its frame buffers, or more packets than
        #   that never came to its NIC;
        # - nothing above decided the run.
        if not is_tx and decided_by == "MTL" and result.return_code == 0:
            shares = network_losses(tx_lines, vrx_window, stdout_lines, m_window)
            if len(sent) < num_sessions:
                # A full link also keeps the sender below the bar.
                detail += f", the sender kept only {len(sent)} sessions at the rate"
                decided_by = "sender"
            elif (
                losses
                and (any if two_ports else all)(lost > 0 for lost in losses)
                and any(MISSED_PKTS.search(line) for line in stdout_lines)
                and (
                    (shares and (min if redundant else max)(shares) > NETWORK_LOSS)
                    or not any(
                        m in line for line in stdout_lines for m in SUT_DROP_MARKERS
                    )
                )
            ):
                detail += f", {sum(losses)} pkts lost between the hosts"
                decided_by = "network"
        rates = m_dev_rate[f"{direction}_rate_history"]
        return {
            "passed": success,
            "decided_by": decided_by,
            "detail": detail,
            "cores_used": len(lcores),
            "loop_ns": loop_time(stdout_lines, m_window, system_sch),
            "mbps": round(statistics.mean(rates)) if rates else 0,
            "ports_mbps": [
                round(rate)
                for rate in port_rates(stdout_lines, m_window, direction)
                if rate > 1
            ],
            "command": measured_app.command,
            "config": measured_app.config,
        }

    finally:
        companion_app.stop_process()


def _spare_cpus(host, port: str, near: bool = False) -> str | None:
    """The CPUs of *host* that are not isolated and not on *port*'s NUMA node, or with
    *near* those on it."""
    try:
        out = host.connection.execute_command(
            f"n=$(cat /sys/bus/pci/devices/{port}/numa_node); [ $n -ge 0 ] || n=0; "
            "cat /sys/devices/system/cpu/online /sys/devices/system/cpu/isolated "
            "/sys/devices/system/node/node$n/cpulist",
            shell=True,
        ).stdout
        online, isolated, node = (out or "").split("\n")[:3]
        spare = set(parse_cpus(online)) - set(parse_cpus(isolated))
        node = set(parse_cpus(node))
        return format_cpus(spare & node if near else spare - node) or None
    except Exception as e:
        logger.warning(f"Host {host.name}: could not read its CPUs: {e}")
    return None


def _compliance_pass(
    iter_kwargs: dict,
    sessions: int,
    cores: int,
    ebu: EbuServer,
    build: str = "",
    prefix: str = "",
) -> dict:
    """EBU LIST's ST 2110-21 verdict on each stream that the TX sends at *sessions*:
    "text", one line, and when captures ran also "narrow" and "streams", their counts,
    "judged", whether LIST judged each stream with no problem, "bad", whether a stream is
    not narrow in a capture with no problem, "groups", a dict for each capture, and
    "failed", one for each stream that is not narrow.

    In a TX case that TX is the measured app.  In an RX case it is the companion
    that feeds the measured RX, so the verdict is on the streams that the RX got.
    The pass is a run of its own, after the result of the case, so that it cannot change
    one.  The streams go multicast, as many to a group as a capture takes.  The PF
    of the TX host's port 1 captures a group at a time while the sessions are steady.  It
    cannot capture what it sends, so a load that uses both ports is judged with the
    sessions that port 0 takes.  *build* names the build of a comparison in the
    captures, and *prefix* goes before the command of the TX.
    """
    is_tx = iter_kwargs["direction"] == "tx"
    tx_host, rx_host = iter_kwargs["tx_host"], iter_kwargs["rx_host"]
    peer = (rx_host, "RX") if is_tx else (tx_host, "TX")  # the companion app
    media = iter_kwargs["media_config"]
    if not getattr(tx_host, "vfs_r", None):
        return {"text": "not judged: the TX host has no port 1 to capture on"}
    _, ports = _port_plan(
        {"tx": tx_host, "rx": rx_host}, media, iter_kwargs["fps"], redundant=False
    )
    load, sessions = sessions, min(sessions, ports[0])
    fps = float(Fraction(pformat_to_exact_fps(iter_kwargs["fps"])))
    pps = frame_packets(media["width"], media["height"]) * fps
    per_group = int(CAPTURE_PPS // pps)
    if not per_group:
        return {
            "text": f"not judged: a stream sends {pps:.0f} packets/s, a capture takes "
            f"{CAPTURE_PPS}"
        }
    groups = math.ceil(sessions / per_group)
    pf = sh(tx_host, f"ls /sys/bus/pci/devices/{tx_host.vfs_r[0]}/physfn/net").strip()
    mode = "sc" if iter_kwargs["single_core"] else "mc"
    dma = "_dma" if iter_kwargs["use_dma"] else ""
    capture = WireCapture(
        tx_host,
        pf,
        f"/tmp/mtl_perf_compliance_{sh(tx_host, 'id -un').strip()}",
        _spare_cpus(tx_host, iter_kwargs["tx_vf"]),
        f"perf_{iter_kwargs['direction']}_{mode}{dma}_{media['height']}p"
        f"{iter_kwargs['fps']}_{sessions}s{build and f'_{build}'}",
    )
    # The TX starts its sessions over rl_overhead, 3 s each, and then settles.  The
    # run then needs FPS_MIN_STEADY_SAMPLES stat dumps of steady traffic for its FPS
    # check, besides the first and the last, which it drops (_steady_window()).  Its
    # test_time is long enough for those and for all the captures, however fast it
    # starts.  It is stopped once both are done.
    settle = sessions * 3 + 30
    steady = (FPS_MIN_STEADY_SAMPLES + 3) * STAT_DUMP_S
    test_time = PHC_WAIT_S + settle + max(groups * CAPTURE_WALL_S, steady) + 30

    def runner(command, cwd, timeout, testcmd, host):
        config = json.loads(
            host.connection.execute_command(
                f"cat {config_file(command)}", shell=True
            ).stdout
        )
        if not is_tx:  # the RX joined the groups and ports that its sender sends
            config = {
                "tx_sessions": [{**e, "dip": e["ip"]} for e in config["rx_sessions"]]
            }
        process = run(
            prefix + command, cwd=cwd, testcmd=testcmd, host=host, background=True
        )
        try:
            why = capture.start(timeout)  # phc2sys locks while the TX starts
            if not why:
                time.sleep(settle)
                why = capture.flooding()
                capture.begin()
            held_until = time.monotonic() + steady
            for address, streams in stream_groups(config):
                if not why and not getattr(process, "running", True):
                    why = f"the {'TX' if is_tx else 'RX'} exited before the capture"
                # The companion must run too.  Without the RX, no port has joined the
                # other groups, and the switch may flood them to every port.  Without
                # the TX, there is nothing to capture.
                if not why and not sh(
                    peer[0], f"pgrep -x '{RXTXAPP_COMMS}'", check=False
                ):
                    why = f"the companion {peer[1]} exited before the capture"
                if why:
                    capture.note(address, streams, why)
                else:
                    capture.capture(address, streams, pps, fps)
            if not why:  # the FPS check of the run has its steady dumps then
                time.sleep(max(0.0, held_until - time.monotonic()))
        finally:
            try:
                capture.stop()
            finally:  # the TX stops even if phc2sys could not be stopped
                try:
                    process.kill(wait=None, with_signal=signal.SIGINT)
                except Exception as e:  # mfd raises while the TX exits, or once it did
                    logger.debug(f"SIGINT to the TX: {e}")
                process.wait(timeout=timeout)
        return process

    logger.info(f"\n  ── Compliance: {sessions} sessions in {groups} groups ──")
    result = {"passed": False, "detail": "it did not start"}
    try:
        result = _run_iteration(
            **{**iter_kwargs, "test_time": test_time},
            num_sessions=sessions,
            cores=cores,
            multicast=per_group,
            runner=runner,
        )
    finally:
        try:
            # The LIST reports of failing groups go to the artifacts with the logs.
            keep = os.path.join(
                os.environ.get("MTL_LOG_FOLDER", PERF_LOG_FOLDER),
                "latest",
                "compliance",
            )
            verdicts = capture.judge(iter_kwargs["build_tx"], ebu, keep)
        finally:
            kill_stale_processes(tx_host, rx_host)
    for stream, verdict in sorted(verdicts.items()):
        logger.info(f"    {stream}: {verdict}")
    groups, failed = [], []
    for address, link in capture.links.items():
        streams = [s for s in capture.pcaps[address][0] if "why" not in verdicts[s]]
        groups.append(
            {
                "group": address,
                "narrow": sum(compliant(verdicts[s]) for s in streams),
                "streams": len(streams),
                "url": link,
                "saved": os.path.basename(capture.saved.get(address) or ""),
            }
        )
        failed += [
            {
                "stream": s,
                "found": f"{verdicts[s]['class']}, failed "
                f"{', '.join(verdicts[s]['failed']) or 'none'}",
                "url": verdicts[s]["link"],
            }
            for s in streams
            if not compliant(verdicts[s]) and verdicts[s]["link"]
        ]
    if not verdicts:
        return {"text": f"not judged: no capture ran, the TX run: {result['detail']}"}
    line = summary(verdicts, capture.problems)
    if sessions < load:
        line += f"; judged with {sessions} of {load} sessions, which fill one port"
    if not result["passed"]:
        line += f"; the run failed: {result['detail']}"
    return {
        "text": line,
        "narrow": sum(map(compliant, verdicts.values())),
        "streams": len(verdicts),
        "judged": result["passed"]
        and not capture.problems
        and not any("why" in v for v in verdicts.values()),
        # A fault of the capture can make a good stream look bad.
        "bad": bool(failed) and not capture.problems,
        "groups": groups,
        "failed": failed,
    }


def _ramp(
    iter_kwargs: dict, sessions: int, cores: int, save=lambda step: None, build=""
) -> dict:
    """The most sessions that the SUT carries, from *sessions* up: perf_ramp.run_ramp().

    A port takes sessions up to its line rate, and then the next one gets them. A redundant
    session needs both ports at once. A single-core case stays on its core. In a multi-core
    case each core takes as many sessions as at the goal, and the sessions above it get
    more cores. *build* names the build of a comparison in the logs."""
    k = iter_kwargs
    redundant = k["redundant"]
    hosts = {"tx": k["tx_host"], "rx": k["rx_host"]}
    builds = {"tx": k["build_tx"], "rx": k["build_rx"]}
    sut = k["direction"]
    # Both apps get the signal, and it ends an app that does not know it.
    if not all(
        perf_ramp.supported(host, f"{builds[side]}/{RXTXAPP_EXE}")
        for side, host in hosts.items()
    ):
        return {
            "sessions": 0,
            "limit": "the RxTxApp of a build has no signal",
            "steps": [],
        }
    media = k["media_config"]
    vfs, ports = _port_plan(hosts, media, k["fps"], redundant)
    most = sum(ports)
    if k["single_core"]:
        most = min(most, SCH_SESSIONS_MAX)
    if most < sessions:
        return {
            "sessions": 0,
            "limit": f"the ports take only {most} sessions",
            "steps": [],
        }

    sut_kwargs, companion_kwargs = _app_kwargs(
        sut,
        sessions,
        cores,
        k["fps"],
        media,
        k["media_file_path"],
        (k["tx_vf"], k["tx_vf_r"]),
        (k["rx_vf"], k["rx_vf_r"]),
        redundant,
        k["single_core"],
    )
    if k["use_dma"]:
        sut_kwargs["dma_dev"] = k["dma_device"]
    apps = {}
    for kwargs in (sut_kwargs, companion_kwargs):
        side = kwargs["direction"]
        # The ramp ends both apps. This is only the end of apps that nobody stops.
        app = RxTxApp(RXTXAPP_PATH)
        app.create_command(**kwargs, test_time=2 * perf_ramp.BUDGET_S)
        _use_ports(app.config, side, sessions, ports, vfs[side])
        for interface in app.config["interfaces"]:
            if "rx_queues_cnt" in interface:
                interface["rx_queues_cnt"] = max(interface["rx_queues_cnt"], max(ports))
        app.prepare_execution(build=builds[side], host=hosts[side])
        command = app.command
        if side == sut and k["sut_app_args"]:
            command += f" {k['sut_app_args']}"
        name = "_".join(
            [
                "ramp",
                sut,
                "sc" if k["single_core"] else "mc",
                *(["dma"] if k["use_dma"] else []),
                *(["redundant"] if redundant else []),
                *([build] if build else []),
                f"{media['height']}p{k['fps']}",
                side,
            ]
        )
        apps[side] = perf_ramp.App(
            hosts[side],
            side,
            command,
            builds[side],
            f"{builds[side]}/tests/acceptance/logs/performance/{name}.log",
        )
    logger.info(
        f"\n{'━' * 70}\n  [IN FLIGHT] from {sessions} up to {most} sessions, "
        f"{' + '.join(map(str, ports))} on the port(s)\n{'━' * 70}"
    )
    try:
        # The case resets the VFs that it uses, and the second port can be one more.
        if any([ensure_vfio_bound(hosts[s], hosts[s].name, vfs[s]) for s in hosts]):
            time.sleep(10)
        result = perf_ramp.run_ramp(
            apps["tx"],
            apps["rx"],
            first=sessions,
            most=most,
            save=save,
            sut=sut,
            fps=float(Fraction(pformat_to_exact_fps(k["fps"]))),
            max_cores=1 if k["single_core"] else None,
            system_sch=None if k["single_core"] else 0,
            redundant=redundant,
            drop_markers=SUT_DROP_MARKERS,
            missed=MISSED_PKTS,
            no_dma=(_no_dma_channel if k["use_dma"] else lambda lines, sessions: False),
        )
    finally:
        kill_stale_processes(hosts["tx"], hosts["rx"])
        # The log of the companion is on the other host, which no artifact collects.
        folder = _results_dir() / "ramp"
        folder.mkdir(parents=True, exist_ok=True)
        for app in apps.values():
            (folder / Path(app.log).name).write_text("\n".join(app.before + app.read()))
    if result["limit"] == perf_ramp.LINE_RATE and most < sum(ports):
        result["limit"] = f"{most} sessions, the most of one scheduler"
    best = next(
        (s for s in reversed(result["steps"]) if s["sessions"] == result["sessions"]),
        {},
    )
    result |= {
        "cores": best.get("cores_used", 0),
        "ports_mbps": best.get("ports_mbps", []),
        "most": most,
    }
    logger.info(f"In flight: {result['sessions']} sessions, limit: {result['limit']}")
    return result


def _results_dir() -> Path:
    """Where the results of this session go: generate_report.py reads them."""
    return Path(os.environ.get("MTL_LOG_FOLDER", PERF_LOG_FOLDER), "latest")


def _host_facts(host) -> str:
    """What of *host* can change a result, from the file of collect_platform_config."""
    try:
        config = json.loads(
            (_results_dir() / f"{host.name}_platform_config.json").read_text()
        )
        software, hardware = config["sw_configuration"], config["hw_configuration"]
        return (
            f"{host.name}: {hardware['cpu']}, {hardware['nic']}, "
            f"kernel {software['kernel']}, microcode {software['microcode']}"
        )
    except Exception as e:
        return f"{host.name}: no platform configuration ({type(e).__name__})"


def _missed(result: dict, sut, companion) -> str:
    """What a person needs to know about a case that did not carry its goal."""
    sessions, cores, _ = result["goal"]
    runs = result["runs"]
    lines = [
        f"{result['case']} did not carry its goal, {sessions} sessions on {cores} "
        f"core(s), in {len(runs)} runs:",
        *(f"  {n}. {run['detail']}" for n, run in enumerate(runs, 1)),
        f"The goal is of: {GOALS['host']}",
        f"SUT {_host_facts(sut)}",
        f"Companion {_host_facts(companion)}",
    ]
    if result["settings"]:
        lines.append(
            f"This run had other settings than the goal ({result['settings']}), so it "
            "judges them and not MTL."
        )
    elif result["result"] == "not decided":
        others = {r["decided_by"] for r in runs} - {"MTL"}
        lines.append(
            f"This does not blame MTL: the {' and the '.join(sorted(others))} decided "
            "most of the runs. Repair that, and run the case again."
        )
    else:
        lines.append(
            "Next: run the last green commit again. If it is red too, the host or the "
            "network changed. If it is green, MTL has a regression: compare the two "
            "versions (doc/development/performance_goals.md)."
        )
    return "\n".join(lines)


def _run_case(
    direction: str,
    redundant: bool,
    single_core: bool,
    fps: int,
    media_file: tuple,
    use_dma: bool,
    hosts: dict,
    mtl_path: str,
    test_time: int,
    loads: list[tuple[int, int]] | None = None,
    sut_app_args: str | None = None,
    compliance: EbuServer | None = None,
    comparison: Comparison | None = None,
) -> None:
    """Carry the goal of the case (goals.yaml): one run, and one more if MTL fails it.
    Then add sessions in flight until MTL or the line rate stops it (_ramp()), which
    cannot fail the case.

    With *loads* (``--num_sessions``), run each of these (sessions, cores) in place of
    the goal.  A single-core case takes those with one core.

    With *compliance*, test_config's ebu_server, a non-redundant case also has EBU
    LIST judge each stream that its TX sends at the goal, after its result
    (_compliance_pass).  In an RX case that TX is the companion.  A TX case fails when
    a stream is not narrow and a second pass does not find each stream narrow.

    With *comparison*, run its two builds in turn with the first of *loads*, or
    COMPARE_SHARE of the goal, and then each one time in flight.
    """
    media_config, media_file_path = media_file
    resolution = f"{media_config['height']}p"
    is_tx = direction == "tx"
    mode_tag = "REDUNDANT " if redundant else ""
    core_tag = "SC" if single_core else "MC"
    dma_tag = " +DMA" if use_dma else ""
    case = (
        f"{mode_tag}{direction.upper()} {core_tag}{dma_tag} @ {fps}fps / {resolution}"
    )
    if single_core and loads:
        loads = [load for load in loads if load[1] == 1]
        if not loads:
            pytest.skip("--num_sessions gives no load for one core")
    if not (loads or case in GOALS["cases"]):
        pytest.fail(
            f"{case} has no goal in goals.yaml. Give the loads to run, for example "
            "--num_sessions '24/1 36/2': 24 sessions on 1 core, then 36 on 2"
        )

    # ── Host assignment ──
    tx_host, rx_host = _get_tx_rx_hosts(hosts, direction)
    sut, companion = (tx_host, rx_host) if is_tx else (rx_host, tx_host)

    for label, host in [("TX", tx_host), ("RX", rx_host)]:
        if not hasattr(host, "vfs") or len(host.vfs) < 1:
            pytest.skip(f"{label} host ({host.name}) needs at least 1 VF")
    if redundant:
        for label, host in [("TX", tx_host), ("RX", rx_host)]:
            if not hasattr(host, "vfs_r") or len(host.vfs_r) < 1:
                pytest.skip(f"Redundant requires VFs on {label} port 1 ({host.name})")

    if (
        single_core
        and not is_tx
        and not use_dma
        and _quota_mbs(media_config["width"], media_config["height"], fps)
        > RX_PKT_LCORE_MBS
    ):
        pytest.skip(
            "An RX session over 40 Gb/s without DMA polls a second lcore, or MTL "
            "refuses it when redundant, so there is no single-core result"
        )

    tx_vf, rx_vf = tx_host.vfs[0], rx_host.vfs[0]
    tx_vf_r = tx_host.vfs_r[0] if redundant else None
    rx_vf_r = rx_host.vfs_r[0] if redundant else None

    # ── DMA setup (RX SUT only) ──
    dma_device = None
    if use_dma:
        dma_device = setup_host_dma_all(
            rx_host,
            rx_vf,
            role="RX",
        )
        if dma_device is None:
            pytest.skip(f"DMA not available on {rx_host.name}")
    dma_label = f" with DMA ({dma_device})" if use_dma else ""

    # Below every skip: a host without VFs or a DSA channel, or a mode that does
    # not apply, is an environment fact, while a wrong source is a
    # misconfiguration and has to be reported as one.
    _check_perf_source_size(tx_host, media_file_path, media_config)

    # ── Paths ──
    build_tx = get_host_mtl_path(tx_host, default=mtl_path)
    build_rx = get_host_mtl_path(rx_host, default=mtl_path)

    # ── Shared kwargs for every _run_iteration call ──
    iter_kwargs = dict(
        direction=direction,
        fps=fps,
        media_config=media_config,
        media_file_path=media_file_path,
        tx_host=tx_host,
        rx_host=rx_host,
        build_tx=build_tx,
        build_rx=build_rx,
        tx_vf=tx_vf,
        rx_vf=rx_vf,
        tx_vf_r=tx_vf_r,
        rx_vf_r=rx_vf_r,
        redundant=redundant,
        single_core=single_core,
        use_dma=use_dma,
        dma_device=dma_device,
        dma_label=dma_label,
        test_time=test_time,
        sut_app_args=sut_app_args,
    )

    # What a reset takes. vfio-pci resets a DMA device itself when RxTxApp opens it.
    # The second port too: a load above the line rate of the first one uses it.
    tx_vfs = [tx_vf, *(getattr(tx_host, "vfs_r", None) or [])[:1]]
    rx_vfs = [rx_vf, *(getattr(rx_host, "vfs_r", None) or [])[:1]]

    logger.info(f"\n{'═' * 70}\n  {case} | test_time={test_time}s\n{'═' * 70}")

    # ── Kill leftover processes, FLR all VFs, clean hugepages ──
    kill_stale_processes(tx_host, rx_host)
    time.sleep(2)
    logger.info("Cleanup before the case: FLR + rebind all VFs, clean hugepages")
    reset_vfio_bindings(tx_host, tx_host.name, tx_vfs)
    reset_vfio_bindings(rx_host, rx_host.name, rx_vfs)
    time.sleep(5)

    last_detail = ""  # of the last run, for the clean-up before the next one

    def _recover() -> None:
        """Clean up after the last run, so that the next run starts clean."""
        # Always kill leftover processes first
        kill_stale_processes(tx_host, rx_host)
        time.sleep(2)

        if _is_crash(last_detail):
            # Full unbind/FLR/rebind after a DPDK crash + hugepage cleanup
            logger.info("  VFIO cleanup (previous iteration crashed)…")
            reset_vfio_bindings(tx_host, tx_host.name, tx_vfs)
            reset_vfio_bindings(rx_host, rx_host.name, rx_vfs)
            logger.info(f"  Waiting {CRASH_RECOVERY_WAIT}s for NIC link recovery…")
            time.sleep(CRASH_RECOVERY_WAIT)
        else:
            # Light check: companion SIGKILL may leave VFs unbound
            rebound = ensure_vfio_bound(
                tx_host,
                tx_host.name,
                tx_vfs,
            )
            rebound |= ensure_vfio_bound(
                rx_host,
                rx_host.name,
                rx_vfs,
            )
            if rebound:
                logger.info(
                    "  VFs rebound after previous run, waiting 10s for link recovery…"
                )
                time.sleep(10)
            else:
                time.sleep(3)

    def _run_one(sessions: int, cores: int, label: str) -> dict:
        """One run of a load, as the "runs" of a result hold it."""
        nonlocal last_detail
        logger.info(
            f"\n{'━' * 70}\n  [{label}] {sessions} session(s) on {cores} core(s)\n"
            f"{'━' * 70}"
        )
        _recover()
        run = {"sessions": sessions, "cores": cores}
        try:
            run |= _run_iteration(num_sessions=sessions, cores=cores, **iter_kwargs)
        except Exception as e:
            logger.error(traceback.format_exc())
            why = " ".join(f"exception: {type(e).__name__}: {e}".split())
            run |= {"passed": False, "decided_by": "host", "detail": why}
        finally:
            kill_stale_processes(tx_host, rx_host)
        last_detail = run["detail"]
        logger.info(
            f"  {'✓' if run['passed'] else '✗'} {sessions} sessions "
            f"{'PASSED' if run['passed'] else 'FAILED'}  ({run['detail']})"
        )
        return run

    def _carry(
        sessions: int, cores: int, label: str, tries: int = 1, runs: list | None = None
    ) -> dict:
        """Run a load until it passes or MTL fails it *tries* times, at most MAX_RUNS
        times. Adds each run to *runs*, saves them, and returns the last one."""
        blamed = 0
        for n in range(1, MAX_RUNS + 1):
            run = _run_one(sessions, cores, f"{label}, RUN {n}")
            if runs is not None:
                result.update(
                    {k: run.pop(k) for k in ("command", "config") if k in run}
                )
                runs.append(run)
                save()
            blamed += run["decided_by"] == "MTL"
            if run["passed"] or blamed == tries or n == MAX_RUNS:
                break
            if run["decided_by"] == "network":
                time.sleep(NETWORK_LOSS_WAIT)
        return run

    if comparison:
        if loads:
            sessions, cores = loads[0]
        else:
            goal, cores, _ = GOALS["cases"][case]
            sessions = int(goal * COMPARE_SHARE)
        # MTL before 26.09 does not read MTL_LCORE_ARGUMENT, so give the CPUs to both.
        if lcores := sh(sut, "echo $MTL_LCORE_ARGUMENT").strip():
            sut_app_args = f"--lcores {lcores} {sut_app_args or ''}".strip()
            iter_kwargs["sut_app_args"] = sut_app_args
        plain_kwargs = dict(iter_kwargs)
        app_cpus = _spare_cpus(sut, tx_vf if is_tx else rx_vf, near=True)
        if not app_cpus:
            pytest.fail(f"{sut.name}: no CPU for the threads of the application")

        def run_once(phase: str) -> bool | None:
            run = _carry(sessions, cores, phase)
            return run["passed"] if run["decided_by"] in ("", "MTL") else None

        def judge(build: str) -> dict:
            if not compliance:
                return {"text": "not judged: test_config has no ebu_server"}
            _recover()
            return _compliance_pass(
                plain_kwargs,
                sessions,
                cores,
                compliance,
                build,
                comparison.prefix,
            )

        def ramp(build: str) -> dict:
            nonlocal last_detail
            _recover()
            result = _ramp(plain_kwargs, sessions, cores, build=build)
            # The search did not go below its first load, so the number is not known.
            if not result["sessions"] and result["limit"] == "MTL":
                result["below"] = sessions
            # The next build needs a reset of the VFs after a crash.
            if any(perf_ramp.ENDED in step["detail"] for step in result["steps"]):
                last_detail = "companion or SUT exited early"
            return result

        iter_kwargs["runner"] = comparison.runner
        # MTL then also prints the time of each tasklet
        iter_kwargs["sut_app_args"] = f"--tasklet_time {sut_app_args or ''}".strip()
        problem = comparison.execute(
            sut,
            build_tx if is_tx else build_rx,
            f"{direction}_{core_tag.lower()}{'_dma' if use_dma else ''}"
            f"{'_redundant' if redundant else ''}_{resolution}{fps}",
            {
                "title": f"{mode_tag}{direction.upper()} {core_tag}{dma_tag}: "
                f"{sessions} x {resolution}{fps}",
                "direction": direction,
                "fps": float(Fraction(pformat_to_exact_fps(fps))),
                "sessions": sessions,
                "test_time": test_time,
                "app_cpus": app_cpus,
            },
            run_once,
            # In an RX case the companion sends, and its build does not change.
            judge if is_tx and not redundant and compliance is not None else None,
            ramp,
        )
        if problem:
            pytest.fail(f"No comparison: {problem}")
        return

    settings = [] if test_time == GOALS["test_time"] else [f"test_time={test_time}"]
    result = {
        "case": case,
        "goal": None if loads else GOALS["cases"][case],
        "result": "not finished",
        "settings": " ".join(settings + ([sut_app_args] if sut_app_args else [])),
        "sut": {"name": sut.name, "vfs": tx_vfs if is_tx else rx_vfs},
        "companion": {"name": companion.name, "vfs": rx_vfs if is_tx else tx_vfs},
        "dma": dma_device or "",
        "runs": [],
        "above_goal": [],
        "achieved": None,
        "compliance": None,
    }
    runs = result["runs"]

    def save() -> None:
        """Save *result*, also when the case is not finished: a job can be cancelled."""
        name = re.sub(r"[^a-z0-9]+", "-", case.lower())
        folder = _results_dir() / "results"
        folder.mkdir(parents=True, exist_ok=True)
        (folder / f"{name}.json").write_text(json.dumps(result, indent=1))

    save()
    if loads:
        failed = [
            f"{sessions}/{cores}"
            for sessions, cores in loads
            if not _carry(sessions, cores, "BY HAND", runs=runs)["passed"]
        ]
        result["result"] = "by hand"
        save()
        if failed:
            pytest.fail(f"{case} did not carry these loads: {' '.join(failed)}")
        return

    sessions, cores, _ = result["goal"]
    last = _carry(sessions, cores, "GOAL", tries=2, runs=runs)
    if last["passed"]:
        result["result"] = "carried"
    elif sum(run["decided_by"] == "MTL" for run in runs) == 2:
        result["result"] = "missed"
    else:
        result["result"] = "not decided"
    save()
    if not last["passed"]:
        pytest.fail(_missed(result, sut, companion))
    logger.log(TEST_PASS, f"{case}: {sessions} sessions on {cores} core(s)")

    # After the result, so that a pass that fails or is cancelled cannot lose it.
    if compliance is not None and not redundant:
        verdict = {"text": "not judged: test_config has no ebu_server"}
        for _ in range(2 if compliance else 0):
            try:
                _recover()
                found = _compliance_pass(iter_kwargs, sessions, cores, compliance)
            except Exception as e:
                found = {"text": f"not judged: {type(e).__name__}: {e}"}
            logger.info(f"Compliance (EBU LIST, ST 2110-21): {found['text']}")
            # Only another verdict takes back one with streams that are not narrow.
            if not verdict.get("failed") or found.get("bad") or found.get("judged"):
                verdict = found
            result["compliance"] = verdict
            save()
            # Also again when the capture had a problem, so that a bad stream gets a verdict.
            if not (is_tx and (verdict.get("bad") or found.get("failed"))):
                break
        result["compliance"] = verdict
        save()

    def check_compliance() -> None:
        """Last, so that a bad verdict does not lose the most sessions."""
        verdict = result["compliance"] or {}
        if is_tx and verdict.get("bad"):
            pytest.fail(
                f"{case}: EBU LIST found streams that are not narrow (ST 2110-21): "
                f"{verdict['text']}\n"
                + "\n".join(
                    f"  {bad['stream']}: {bad['found']}, {bad['url']}"
                    for bad in verdict["failed"]
                )
            )

    if result["settings"]:  # they say nothing about the goal
        check_compliance()
        return

    def save_step(step: dict) -> None:
        result["above_goal"].append(step)
        # A cancelled job keeps the best load.
        if step["passed"]:
            result["achieved"] = {
                "sessions": step["sessions"],
                "cores": step["cores_used"],
                "limit": "not finished",
                "ports_mbps": step["ports_mbps"],
            }
        save()

    try:
        _recover()
        achieved = _ramp(iter_kwargs, sessions, cores, save_step)
    except Exception as e:  # it says nothing about the goal
        logger.warning(traceback.format_exc())
        achieved = result["achieved"] or {"sessions": 0}
        achieved["limit"] = f"{type(e).__name__}: {e}"
    achieved.pop("steps", None)  # above_goal has them
    # The run of the goal carried it, whatever the first step in flight did.
    if achieved["sessions"] < sessions:
        if achieved["limit"] == "MTL":
            achieved["limit"] = "MTL, at the goal in flight"
        achieved |= {
            "sessions": sessions,
            "cores": last["cores_used"],
            "ports_mbps": last["ports_mbps"],
        }
    result["achieved"] = achieved
    save()
    check_compliance()


# ── Common parametrize decorators (shared across all 4 test functions) ──

_PERF_MARKS = [
    pytest.mark.performance,
    pytest.mark.parametrize(
        "media_file",
        [
            yuv_files_422rfc10["ParkJoy_1080p_24frames"],
            yuv_files_422rfc10["ParkJoy_4K_24frames"],
            yuv_files_422rfc10["Penguin_8K_24frames"],
        ],
        indirect=["media_file"],
        ids=["1080p", "2160p", "4320p"],
    ),
    pytest.mark.parametrize(
        "fps",
        [25, 29, 50, 59],
        ids=["25fps", "29fps", "50fps", "59fps"],
    ),
    pytest.mark.parametrize(
        "single_core",
        [True, False],
        ids=["single_core", "multi_core"],
    ),
]


def _apply_perf_marks(func):
    """Apply all shared performance parametrize marks to a test function."""
    for mark in reversed(_PERF_MARKS):
        func = mark(func)
    return func


# DMA takes over the copy of the packets into the frame, which only RX has.
_no_dma = pytest.mark.parametrize("use_dma", [False], ids=["no_dma"])
_dma_or_not = pytest.mark.parametrize("use_dma", [False, True], ids=["no_dma", "dma"])


@pytest.fixture
def run_case(
    request,
    hosts,
    mtl_path,
    test_time,
    nic_port_list,
    single_core,
    fps,
    media_file,
    use_dma,
    test_config,
    prepare_ramdisk,
    num_sessions,
    sut_app_args,
    perf_compliance,
):
    """_run_case() of the case and the options of this run."""
    return partial(
        _run_case,
        single_core=single_core,
        fps=fps,
        media_file=media_file,
        use_dma=use_dma,
        hosts=hosts,
        mtl_path=mtl_path,
        test_time=test_time,
        loads=num_sessions,
        sut_app_args=sut_app_args,
        compliance=(
            EbuServer.of(test_config.get("ebu_server")) if perf_compliance else None
        ),
        comparison=Comparison.of(request.config),
    )


@_no_dma
@_apply_perf_marks
def test_tx(run_case) -> None:
    """The SUT carries the TX sessions of its goal."""
    run_case("tx", redundant=False)


@_dma_or_not
@_apply_perf_marks
def test_rx(run_case) -> None:
    """The SUT carries the RX sessions of its goal."""
    run_case("rx", redundant=False)


@_no_dma
@_apply_perf_marks
def test_tx_redundant(run_case) -> None:
    """The SUT carries the ST 2022-7 TX sessions of its goal."""
    run_case("tx", redundant=True)


@_dma_or_not
@_apply_perf_marks
def test_rx_redundant(run_case) -> None:
    """The SUT carries the ST 2022-7 RX sessions of its goal."""
    run_case("rx", redundant=True)
