# SPDX-License-Identifier: BSD-3-Clause
# Copyright(c) 2026 Intel Corporation

import copy
import datetime
import json
import logging
import os
import re
import shlex
import shutil
import time
import zlib
from typing import Any, Dict

import pytest
from common.collect_platform_info import collect_platform_info
from common.host_setup import check_hugepages, ensure_pf_up
from common.mtl_manager.mtlManager import MtlManager
from common.nicctl import InterfaceSetup, Nicctl
from create_pcap_file.netsniff import (
    DROP_AFTER_TAP_PREF,
    NetsniffRecorder,
    calculate_packets_per_frame,
)
from mfd_common_libs.custom_logger import add_logging_level
from mfd_common_libs.log_levels import TEST_FAIL, TEST_INFO, TEST_PASS
from mfd_connect.exceptions import ConnectionCalledProcessError
from mtl_engine import ip_pools
from mtl_engine.const import (
    FFMPEG_PATH,
    FRAMES_CAPTURE,
    ISOLATE_SH,
    LOG_FOLDER,
    NIC_FAMILY_BY_DEVICE_ID,
    PERF_LOG_FOLDER,
    RXTXAPP_PATH,
    TESTCMD_LVL,
    TXPP_FAMILIES,
)
from mtl_engine.csv_report import csv_add_test, csv_write_report, get_compliance_result
from mtl_engine.execute import kill_stale_processes
from mtl_engine.ffmpeg import FFmpeg
from mtl_engine.gstreamer import GStreamer
from mtl_engine.integrity_session import IntegritySession
from mtl_engine.pcap_compliance import (
    NO_COMPLIANCE,
    ComplianceSession,
    unparsable_reason,
)
from mtl_engine.ramdisk import Ramdisk
from mtl_engine.root_steps import REFUSED, as_root, pkill_cmd, root_unless
from mtl_engine.rxtxapp import RxTxApp
from mtl_engine.stash import (
    clear_issue,
    clear_result_log,
    clear_result_media,
    clear_result_note,
    get_issue,
    get_result_note,
    remove_result_media,
)
from pytest_mfd_config.models.topology import TopologyModel
from pytest_mfd_logging.amber_log_formatter import AmberLogFormatter

logger = logging.getLogger(__name__)


class _SshPollingFilter(logging.Filter):
    """Suppress repetitive SSH process-polling logs.

    Filters out:
    - CMD lines executing pgrep / ps-aux polling commands
    - OUT lines whose only payload is a PID number (polling responses)
    - "Not found PID in system" status messages
    """

    _NOISE_PATTERNS = ("pgrep -P", "ps aux | grep 'true", "Not found PID in system")
    _PID_ONLY_RE = re.compile(r"^output:\s*stdout>>\s*\d+\s*$", re.DOTALL)

    def filter(self, record: logging.LogRecord) -> bool:
        msg = record.getMessage()
        if any(p in msg for p in self._NOISE_PATTERNS):
            return False
        if self._PID_ONLY_RE.match(msg):
            return False
        return True


logging.getLogger("mfd_connect.ssh").addFilter(_SshPollingFilter())
logging.getLogger("mfd_connect.process.ss").addFilter(_SshPollingFilter())


phase_report_key = pytest.StashKey[Dict[str, pytest.CollectReport]]()

# Store extra host config fields that aren't in the TopologyModel schema
# Key: host name, Value: dict of extra fields (e.g., build_path)
_host_extra_config: Dict[str, Dict[str, Any]] = {}


# Known extra fields that we allow in host config but TopologyModel doesn't support
HOST_EXTRA_FIELDS = ["build_path"]


def _extract_extra_fields(config: dict) -> dict:
    """
    Extract extra fields from topology config that aren't supported by TopologyModel.

    This allows us to add custom fields like build_path to host configs without
    breaking the pydantic validation.

    Returns a cleaned config dict suitable for TopologyModel.
    """
    _host_extra_config.clear()

    cleaned = copy.deepcopy(config)

    # List of top-level fields to strip (not validated by TopologyModel)
    TOP_LEVEL_EXTRA_FIELDS = ["host_mtl_paths"]

    # Remove top-level extra fields that TopologyModel doesn't understand
    for field in TOP_LEVEL_EXTRA_FIELDS:
        if field in cleaned:
            # Store in special key for retrieval
            _host_extra_config[f"__toplevel__{field}"] = cleaned.pop(field)
            logger.debug(f"Extracted top-level config: {field}")

    # Extract extra fields from hosts
    for host_cfg in cleaned.get("hosts", []):
        host_name = host_cfg.get("name")
        if host_name:
            extras = {}
            for field in HOST_EXTRA_FIELDS:
                if field in host_cfg:
                    extras[field] = host_cfg.pop(field)
            if extras:
                _host_extra_config[host_name] = extras
                logger.debug(f"Extracted extra config for {host_name}: {extras}")

    return cleaned


def get_host_extra_config(host_name: str) -> Dict[str, Any]:
    """Get extra configuration fields for a host (e.g., build_path)."""
    return _host_extra_config.get(host_name, {})


def get_toplevel_extra_config(field_name: str) -> Any:
    """Get top-level extra config field (e.g., host_mtl_paths)."""
    return _host_extra_config.get(f"__toplevel__{field_name}")


def get_host_mtl_paths() -> Dict[str, str]:
    """Get the host_mtl_paths config dictionary."""
    return get_toplevel_extra_config("host_mtl_paths") or {}


def is_host_sut(host) -> bool:
    """Return True if *host* has role ``sut`` (System Under Test / DUT).

    Checks host.topology.role first (runtime Host object), then falls back
    to the ``is_dut`` flag for backward compatibility.
    """
    topology_model = getattr(host, "topology", None)
    if topology_model is not None:
        role = getattr(topology_model, "role", None)
        if role is not None:
            return str(role) == "sut"
        # Fallback: old-style is_dut bool
        is_dut = getattr(topology_model, "is_dut", None)
        if is_dut is not None:
            return bool(is_dut)
    return True  # default assumption


def get_host_mtl_path(host, default: str = "") -> str:
    """Return the MTL build path for a specific host.

    Checks (in order): host.topology.extra_info.mtl_path,
    host_mtl_paths dict, build_path extra config, *default*.
    """
    # 1) extra_info on the topology model
    topology_model = getattr(host, "topology", host)
    extra_info = getattr(topology_model, "extra_info", None)
    if extra_info is not None:
        path = None
        if isinstance(extra_info, dict):
            path = extra_info.get("mtl_path")
        else:
            path = getattr(extra_info, "mtl_path", None)
        if path:
            return path

    # 2) host_mtl_paths top-level config
    host_name = getattr(host, "name", "")
    paths = get_host_mtl_paths()
    if host_name and host_name in paths:
        return paths[host_name]

    # 3) build_path in extra config
    extra = get_host_extra_config(host_name)
    if "build_path" in extra:
        return extra["build_path"]

    return default


def get_host_media_path(host, default: str = "/mnt/media") -> str:
    """Return the media source path for a specific host.

    Checks host.topology.extra_info.media_path, falls back to *default*.
    """
    topology_model = getattr(host, "topology", host)
    extra_info = getattr(topology_model, "extra_info", None)
    if extra_info is not None:
        path = None
        if isinstance(extra_info, dict):
            path = extra_info.get("media_path")
        else:
            path = getattr(extra_info, "media_path", None)
        if path:
            return path
    return default


@pytest.fixture(scope="session")
def topology(topology_config: dict) -> TopologyModel:
    """
    Create topology model from config file data.

    This overrides the default pytest_mfd_config topology fixture to allow
    extra fields like build_path in host configurations.
    """
    logger.debug("Creating Topology model with extra field support.")
    cleaned_config = _extract_extra_fields(topology_config)
    return TopologyModel(**cleaned_config)


def _get_active_vf_pf_indices(host) -> set:
    """Return the set of network_interfaces indices that have active VFs.

    This tracks which Physical Functions are currently used for DPDK test
    traffic (VFs bound to vfio-pci).  The information is populated by the
    session-scoped ``nic_port_list`` fixture which stores ``host.vfs``
    (primary, index 0) and ``host.vfs_r`` (redundant, index 1).
    """
    indices: set[int] = set()
    if getattr(host, "vfs", None):
        indices.add(0)  # Primary port — always interface index 0
    if getattr(host, "vfs_r", None):
        indices.add(1)  # Redundant port — always interface index 1
    return indices


def _select_sniff_interface(host, capture_cfg: dict, *, single_host: bool = True):
    """Choose the best network interface for netsniff-ng packet capture.

    Selection priority:

    1. **Explicit config** — ``sniff_interface``, ``sniff_interface_index``,
       or ``sniff_pci_device`` in *capture_cfg*.  Useful when the operator
       knows the exact interface to use.
    2. **Auto-select** — topology-aware heuristic:

       * *Single-host loopback* (``single_host=True``): the TX VF is on the
         primary port (index 0) and the RX VF on the redundant port
         (index 1), wired together.  ST 2110-21 timing must be measured from
         hardware RX timestamps, which the NIC only attaches to **received**
         packets -- capturing on the TX/egress PF yields software timestamps
         (smeared by RX interrupt coalescing -> false VRX/Cinst).  We
         therefore capture on the **receive-side** PF: the highest-index PF
         by topology convention (TX=index 0 egress, RX=highest index),
         independent of VF-pool population timing.
       * *Multi-host* (``single_host=False``): traffic arrives over the
         physical wire, so any PF on the capture host can observe it.
         We **prefer** a PF that does *not* host VFs to avoid resource
         contention between DPDK and kernel-mode netsniff-ng.

    3. **Fallback** — for single-host with two or more PFs the highest-index
       (receive-side) PF is used even when VF information is not yet
       available; ``network_interfaces[0]`` only for a lone PF.
    """

    def _pci_device_id(nic) -> str:
        """Return lowercased PCI vendor:device identifier (e.g., '8086:1592')."""
        return f"{nic.pci_device.vendor_id}:{nic.pci_device.device_id}".lower()

    # --- 1. Explicit overrides from capture_cfg --------------------------
    sniff_interface = capture_cfg.get("sniff_interface")
    if sniff_interface:
        for nic in host.network_interfaces:
            if nic.name == str(sniff_interface):
                return nic
        available = [
            f"{nic.name} ({nic.pci_address.lspci})" for nic in host.network_interfaces
        ]
        raise RuntimeError(
            f"capture_cfg.sniff_interface={sniff_interface} not found on host {host.name}. "
            f"Available interfaces: {', '.join(available)}"
        )

    sniff_interface_index = capture_cfg.get("sniff_interface_index")
    if sniff_interface_index is not None:
        return host.network_interfaces[int(sniff_interface_index)]

    sniff_pci_device = capture_cfg.get("sniff_pci_device")
    if sniff_pci_device:
        target = str(sniff_pci_device).lower()

        direct_matches = [
            nic for nic in host.network_interfaces if target == _pci_device_id(nic)
        ]
        if direct_matches:
            if len(direct_matches) == 1:
                return direct_matches[0]
            # Ambiguous (e.g. dual-port NIC: both ports share vendor:device).
            # single-host -> highest-index (RX-side) PF; multi-host -> PF without VFs.
            if single_host:
                return direct_matches[-1]
            vf_pf_indices = _get_active_vf_pf_indices(host)
            active_pfs = [
                nic
                for nic in direct_matches
                if host.network_interfaces.index(nic) in vf_pf_indices
            ]
            inactive_pfs = [nic for nic in direct_matches if nic not in active_pfs]
            if inactive_pfs:
                return inactive_pfs[0]
            return direct_matches[0]

        available = [
            f"{nic.name} ({nic.pci_address.lspci})" for nic in host.network_interfaces
        ]
        raise RuntimeError(
            f"capture_cfg.sniff_pci_device={sniff_pci_device} not found on host {host.name}. "
            f"Available interfaces: {', '.join(available)}"
        )

    # --- 2. Auto-select based on VF placement and topology ---------------
    if single_host:
        # Loopback: capture on the receive-side (highest-index) PF; the NIC only
        # attaches hardware RX timestamps to received packets, and ST 2110-21
        # timing needs them. Capturing the TX/egress PF gives false VRX/Cinst.
        if len(host.network_interfaces) >= 2:
            logger.debug(
                "Single-host: selecting capture interface %s (receive-side PF, "
                "topology order)",
                host.network_interfaces[-1].name,
            )
            return host.network_interfaces[-1]
    else:
        # Multi-host: wire traffic is visible on any PF.  Prefer one
        # without active VFs so netsniff-ng doesn't compete with DPDK
        # for the VFIO group resources.
        vf_pf_indices = _get_active_vf_pf_indices(host)
        for i, nic in enumerate(host.network_interfaces):
            if i not in vf_pf_indices:
                logger.debug(
                    "Multi-host: selecting capture interface %s (PF without VFs)",
                    nic.name,
                )
                return nic
        # All PFs have VFs — use the first one (the PF itself
        # stays in kernel mode; only VFs are vfio-pci).
        logger.debug(
            "Multi-host: all PFs have VFs, falling back to %s",
            host.network_interfaces[0].name,
        )
        return host.network_interfaces[0]

    # --- 3. Fallback (no VF info yet) ------------------------------------
    return host.network_interfaces[0]


def _select_sniff_interface_name(
    host, capture_cfg: dict, *, single_host: bool = True
) -> str:
    return _select_sniff_interface(host, capture_cfg, single_host=single_host).name


def _sniff_cfg(request, capture_cfg: dict) -> dict:
    """Return capture_cfg, or only the test's sniff_interface_index marker if set."""
    marker = request.node.get_closest_marker("sniff_interface_index")
    if marker is None:
        return capture_cfg
    return {"sniff_interface_index": marker.args[0]}


def _select_capture_host(hosts: dict):
    return hosts["client"] if "client" in hosts else list(hosts.values())[0]


_REAP_GRACE_SEC = 0.3  # Grace period between SIGTERM and SIGKILL for ptp daemons
_PHC_SYNC_THRESHOLD_NS = 2000  # Capture PHC must track TAI this tightly
_PHC_SYNC_TIMEOUT_SEC = 30  # Max wait for phc2sys to converge before capturing


def _reap_ptp_daemons(host, *, patterns=("phc2sys", "ptp4l")) -> None:
    """Forcefully kill any ptp4l/phc2sys daemons.

    Required because the process handle can be a root process (see _phc_cmd):
    when the SSH user is not root, ``process.kill()`` then fails with EPERM and
    raises, and the daemon persists. Leaked daemons hold
    stale ``struct ptp_clock *`` across SR-IOV VF cycling and have been seen to
    trigger ``ice``-driver use-after-free in ``ptp_clock_index()``, hanging the
    host. Always cleanup via ``pkill`` on the argv, not via the process handle.
    """
    for name in patterns:
        try:
            host.connection.execute_command(
                pkill_cmd("TERM", name), shell=True, expected_return_codes=None
            )
        except Exception as e:
            logger.debug("pkill -TERM %s: %s", name, e)
    time.sleep(_REAP_GRACE_SEC)
    for name in patterns:
        try:
            host.connection.execute_command(
                pkill_cmd("KILL", name), shell=True, expected_return_codes=None
            )
        except Exception as e:
            logger.debug("pkill -KILL %s: %s", name, e)


def _host_tai_utc_offset(host) -> int:
    """Return the host's current TAI-UTC offset in seconds (0 or e.g. 37).

    The transmitters time their RTP timestamps off ``CLOCK_TAI`` (RxTxApp via
    ``app_platform.h``, FFmpeg via the plugin's ``ptp_get_time_fn``), which the
    kernel derives from ``CLOCK_REALTIME`` plus this offset. Reading the live
    value is what puts the capture PHC on the transmitter's clock, so whatever
    the host reports is the right answer -- including 0, which simply means
    both ends sit on UTC. Never impose an offset instead: it is host-wide
    state, and moving it would step the media clock of any session already
    streaming.

    ``host`` is the capture host, so this holds while the transmitter runs
    there too -- every ``tests/single/`` case, and so every capture CI takes.
    A dual-host capture would have to read the offset on the sending host.
    """
    cmd = (
        "python3 -c 'import time;"
        "print(round(time.clock_gettime(time.CLOCK_TAI)"
        "-time.clock_gettime(time.CLOCK_REALTIME)))'"
    )
    out = host.connection.execute_command(cmd, expected_return_codes={0}).stdout
    text = (out or "").strip()
    if not text:
        # Never fall back to 0: it is a legitimate offset, so a silent default
        # would be indistinguishable from a host that really reports 0.
        raise RuntimeError(
            f"Reading the TAI-UTC offset on {host.name} produced no output: {cmd}"
        )
    return int(text)


# SDBQ-4493: phc2sys measures the PHC with PTP_SYS_OFFSET_PRECISE (the PCIe
# PTM cross timestamp) when the driver has it, and linuxptp 4.0 cannot select
# another method. On mtl-runner-9 the E830 PTM cross timestamp has been wrong by
# about 0.93 s since the PF cases of KahawaiTest set its PHC, while the plain
# register read (PTP_SYS_OFFSET_EXTENDED) stays correct. An ice reload does
# not clear it; a power cycle does. Then phc2sys cannot hold sync, or holds
# the PHC 0.93 s off TAI and EBU LIST rejects each stream.
_PTM_CHECK_LIMIT_NS = 10_000
_PTM_CHECK_PY = r"""
import fcntl, os, struct, sys
fd = os.open(sys.argv[1], os.O_RDONLY)
io = lambda nr, size: (3 << 30) | (size << 16) | (61 << 8) | nr
ns = lambda b, o: (lambda s, n: s * 10**9 + n)(*struct.unpack_from("<qI", b, o))
diffs = []
for _ in range(5):
    p = bytearray(64)
    try:
        fcntl.ioctl(fd, io(8, 64), p)
    except OSError:
        sys.exit(print("none"))
    e = bytearray(1216)
    struct.pack_into("<I", e, 0, 5)
    fcntl.ioctl(fd, io(9, 1216), e)
    o = min((16 + 48 * i for i in range(5)), key=lambda o: ns(e, o + 32) - ns(e, o))
    ext = ns(e, o + 16) - (ns(e, o) + ns(e, o + 32)) // 2
    diffs.append(ns(p, 0) - ns(p, 16) - ext)
print(sorted(diffs)[2])
"""


def _phc_dev(iface: str) -> str:
    """Return the /dev/ptpN path of ``iface`` as a shell expression."""
    return (
        f"/dev/ptp$(ethtool -T {shlex.quote(iface)} | "
        "awk '/PTP Hardware Clock/{print $NF}')"
    )


def _phc_cmd(host, iface: str, command: str) -> str:
    """Return *command* with the rights that it needs to set the PHC of ``iface``."""
    return root_unless(host, f"-w {_phc_dev(iface)}", command)


def _ptm_crosststamp_error_ns(host, iface: str):
    """Return PRECISE minus EXTENDED PHC offset of ``iface`` in ns, or None.

    None means the check cannot run (no PHC, no PRECISE support, an error):
    the capture then goes on as before.
    """
    cmd = _phc_cmd(
        host,
        iface,
        f"python3 -I -c {shlex.quote(_PTM_CHECK_PY)} {_phc_dev(iface)}",
    )
    try:
        out = host.connection.execute_command(cmd, expected_return_codes=None).stdout
        return int((out or "").strip().splitlines()[-1])
    except Exception as e:
        logger.debug("PTM cross timestamp check on %s: %s", iface, e)
        return None


def _start_capture_phc_sync(host, iface: str):
    """Discipline the capture NIC's PHC to TAI for the capture.

    ST 2110-21 compliance needs hardware (on-wire) capture timestamps so RX
    interrupt coalescing cannot smear packet spacing. Those timestamps come
    from the NIC PHC, which free-runs -- its absolute offset from the RTP media
    epoch makes ST 2110-21 VRX fail. The transmitters read ``CLOCK_TAI``, so we
    discipline the PHC onto that same clock: ``phc2sys -s CLOCK_REALTIME`` tracks
    the system clock (UTC) and ``-O <tai_utc_offset>`` adds the host's live
    TAI-UTC offset, reproducing ``CLOCK_TAI`` on the PHC. The wall clock is the
    source and is never adjusted.

    The function blocks until the PHC has actually converged onto TAI --
    starting the capture while phc2sys is still slewing a tens-of-ms offset
    makes ST 2110-21 VRX fail even with flawless on-wire pacing.

    Returns the process handle or raises if synchronization fails. Always reap
    via :func:`_reap_ptp_daemons`, never via the handle (it can be a root process).
    """
    ptm_error_ns = _ptm_crosststamp_error_ns(host, iface)
    if ptm_error_ns is not None and abs(ptm_error_ns) > _PTM_CHECK_LIMIT_NS:
        pytest.xfail(
            f"SDBQ-4493: host fault on {host.name}: the PTM cross timestamp of "
            f"the {iface} PHC is {ptm_error_ns / 1e6:+.3f} ms off its register "
            "read, so phc2sys cannot put the capture PHC on TAI. A power cycle "
            "of the host clears it."
        )
    # Clear any straggler before starting a fresh one.
    _reap_ptp_daemons(host, patterns=("phc2sys",))
    log_path = f"/tmp/phc2sys-{iface}.log"
    # phc2sys ``-O`` drives the slave (PHC) to ``master + O``.
    tai_utc_offset = _host_tai_utc_offset(host)
    # ``-S 0.001`` steps the (free-running) PHC straight onto TAI when the
    # initial offset exceeds 1ms instead of slewing for tens of seconds;
    # once synced the offset stays sub-microsecond so no further steps occur.
    cmd = _phc_cmd(
        host,
        iface,
        f"phc2sys -s CLOCK_REALTIME -c '{iface}' -O {tai_utc_offset} -S 0.001 -m",
    )
    logger.info(f"Starting phc2sys to sync capture PHC to TAI: {cmd}")
    try:
        proc = host.connection.start_process(
            cmd, stderr_to_stdout=True, output_file=log_path
        )
    except Exception as e:
        _reap_ptp_daemons(host, patterns=("phc2sys",))
        raise RuntimeError(f"Failed to start phc2sys on {iface}: {e}") from e
    time.sleep(0.2)  # fail fast (e.g. iface has no PHC)
    if not proc.running:
        _reap_ptp_daemons(host, patterns=("phc2sys",))
        raise RuntimeError(f"phc2sys exited on {iface}; inspect {log_path}")
    # Wait for the PHC to actually converge. Capturing before convergence leaves
    # a large fixed PHC<->TAI offset (a free-running PHC can be tens of ms off
    # the media clock); that offset fails ST 2110-21 VRX even with perfect
    # on-wire pacing.
    if not _wait_phc_sync_converged(host, log_path) or not proc.running:
        _reap_ptp_daemons(host, patterns=("phc2sys",))
        raise RuntimeError(
            f"phc2sys did not hold sync on {iface} (no in-tolerance offset "
            f"within {_PHC_SYNC_TIMEOUT_SEC}s, or it exited); inspect {log_path}"
        )
    return proc


def _wait_phc_sync_converged(host, log_path: str) -> bool:
    """Poll the phc2sys ``-m`` log until the reported offset is in tolerance.

    phc2sys prints lines like ``... sys offset 83 s2 freq -12618 delay 572``;
    we read the most recent offset and return ``True`` once it is within
    :data:`_PHC_SYNC_THRESHOLD_NS`, or ``False`` on timeout.
    """
    pattern = re.compile(r"offset\s+(-?\d+)")
    deadline = time.monotonic() + _PHC_SYNC_TIMEOUT_SEC
    while time.monotonic() < deadline:
        time.sleep(1)
        try:
            out = host.connection.execute_command(
                f"tail -n 1 '{log_path}'", expected_return_codes=None
            ).stdout
        except Exception as e:
            logger.debug("reading phc2sys log %s failed: %s", log_path, e)
            continue
        match = pattern.search(out or "")
        if match and abs(int(match.group(1))) < _PHC_SYNC_THRESHOLD_NS:
            logger.info("phc2sys converged: offset=%sns", match.group(1))
            return True
    return False


@pytest.fixture(scope="session", autouse=True)
def reap_leaked_phc_daemons(hosts):
    """Wipe any phc2sys/ptp4l stragglers at session start AND end.

    Defends against host hangs caused by leaked daemons from a previously
    crashed session colliding with ``ice`` SR-IOV teardown
    (use-after-free in ``ptp_clock_index``). See _reap_ptp_daemons.
    """
    for host in hosts.values():
        _reap_ptp_daemons(host)
    yield
    for host in hosts.values():
        _reap_ptp_daemons(host)


@pytest.fixture(scope="function")
def ptp_sync(request, test_config: dict, hosts):
    """Keep every external PTP daemon off the PHC for ``@pytest.mark.ptp`` tests.

    Historical design ran phc2sys for every pcap-capturing test, which
    multiplied the root+kill leak (see _reap_ptp_daemons) into 8+ daemons in
    seconds and disciplined CLOCK_REALTIME backward by hundreds of ms against
    a free-running PHC (no grandmaster on the test fabric) -- enough to
    corrupt systemd-journald. We now:

    * early-return for non-@pytest.mark.ptp tests (no daemon at all);
    * for @pytest.mark.ptp tests, run no daemon either -- MTL's internal PTP
      owns the NIC PHC here: it seeds it in ``dev_start_timesync()`` and then
      steers it with ``rte_eth_timesync_adjust_time()``. Both ports of an E810
      share one PHC, so a ptp4l slaving the capture port steers the very clock
      MTL is steering. Two servos each apply the full grandmaster correction and
      the capture ends up one whole offset away from the timescale MTL stamps
      RTP with, which is what ``packet_ts_vs_rtp_ts`` then reports. Leaving the
      PHC to MTL puts the pcap and the RTP timestamps on one clock by
      construction -- see also the phc2sys skip in :func:`pcap_capture`;
    * cleanup via ``pkill`` on the argv, never via the process handle.
    """
    if not request.node.get_closest_marker("ptp"):
        yield
        return

    capture_cfg = test_config.get("capture_cfg", {})
    if not (capture_cfg and capture_cfg.get("enable")):
        yield
        return

    host = _select_capture_host(hosts)
    is_single_host = len(hosts) == 1
    capture_iface = _select_sniff_interface_name(
        host, capture_cfg, single_host=is_single_host
    )

    # A daemon leaked by a previous test/session would steer the PHC against
    # MTL for the whole run, so clear the field and hand the clock to MTL.
    _reap_ptp_daemons(host)
    logger.info(
        f"@pytest.mark.ptp: leaving the {capture_iface} PHC to MTL's internal PTP"
    )

    try:
        yield
    finally:
        # NEVER rely on ptp4l_process.kill() -- it only signals the bash
        # wrapper, leaking the actual ptp4l (root) into PID 1.
        _reap_ptp_daemons(host)


@pytest.hookimpl(wrapper=True, tryfirst=True)
def pytest_runtest_makereport(item, call):
    # execute all other hooks to obtain the report object
    rep = yield

    # store test results for each phase of a call, which can
    # be "setup", "call", "teardown"
    item.stash.setdefault(phase_report_key, {})[rep.when] = rep

    return rep


def _phase_incomplete(request) -> bool:
    """True when setup or the test body failed or skipped.

    Teardown runs regardless, so an oracle that enforces "you must have
    dispatched me" needs this to tell a test that skipped the check from one
    that never reached it.
    """
    report = request.node.stash.get(phase_report_key, {})
    return any(rep.failed or rep.skipped for rep in report.values())


@pytest.fixture(scope="session")
def media(test_config: dict) -> str:
    media = test_config.get("media_path", "/opt/intel/media")
    os.environ["media"] = media
    return media


@pytest.fixture(scope="session")
def mtl_path(test_config: dict) -> str:
    mtl_path = test_config.get("mtl_path")
    if not mtl_path:
        # Fall back to per-host topology paths or workspace default.
        # Many tests now use get_host_mtl_path() per-host instead of this
        # global fixture.  Provide a sensible default so fixtures that
        # depend on mtl_path (e.g. nic_port_list) still work.
        host_paths = get_host_mtl_paths()
        if host_paths:
            mtl_path = next(iter(host_paths.values()))
        else:
            # conftest.py is at <mtl_root>/tests/acceptance/conftest.py
            mtl_path = os.path.dirname(
                os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
            )  # …/Media-Transport-Library
    return mtl_path


@pytest.fixture(scope="session", autouse=True)
def keep(request):
    keep = request.config.getoption("--keep", None)
    if keep is None:
        keep = "none"
    if keep.lower() not in ["all", "failed", "none"]:
        raise RuntimeError(f"Wrong option --keep={keep}")
    os.environ["keep"] = keep.lower()
    return keep.lower()


@pytest.fixture(scope="session", autouse=True)
def dmesg(request):
    dmesg = request.config.getoption("--dmesg", None)
    if dmesg is None:
        dmesg = "keep"
    if dmesg.lower() not in ["clear", "keep"]:
        raise RuntimeError(f"Wrong option --dmesg={dmesg}")
    os.environ["dmesg"] = dmesg.lower()
    return dmesg.lower()


@pytest.fixture(scope="function", autouse=True)
def fixture_remove_result_media(request):
    clear_result_media()
    yield

    if os.environ["keep"] == "all":
        return
    if os.environ["keep"] == "failed":
        report = request.node.stash[phase_report_key]
        if "call" in report and report["call"].failed:
            return
    remove_result_media()


@pytest.fixture(scope="session")
def dma_port_list(request):
    dma = request.config.getoption("--dma")
    assert dma is not None, "--dma parameter not provided"
    return dma.split(",")


@pytest.fixture(scope="session")
def nic_family(hosts: dict) -> str:
    """Family of the DUT NIC: e810, e830, e835, or unknown.

    The first entry of ``network_interfaces`` is the device under test; later
    entries are capture NICs and must not decide capability skips.
    """
    host = list(hosts.values())[0]
    device_id = str(host.network_interfaces[0].pci_device.device_id).lower()
    return NIC_FAMILY_BY_DEVICE_ID.get(device_id, "unknown")


@pytest.fixture(autouse=True)
def _capability_gate(request, nic_family):
    """Skip tests whose capability markers the DUT cannot satisfy."""
    if request.node.get_closest_marker("requires_txpp"):
        if nic_family not in TXPP_FAMILIES:
            pytest.skip(f"{nic_family} has no TxPP launch-time engine")

    marker = request.node.get_closest_marker("requires_nic_family")
    if marker and nic_family not in marker.args:
        pytest.skip(f"needs NIC family {'/'.join(marker.args)}, DUT is {nic_family}")

    if request.node.get_closest_marker("requires_dsa"):
        if not request.config.getoption("--dma"):
            pytest.skip("needs a DSA device; --dma not provided")


@pytest.fixture(scope="session")
def host_dma_devices(hosts: dict, mtl_path) -> None:
    """Best-effort: bind a DMA channel on each host's primary port NUMA node
    and store it as host.dma_device (None on a host that serves none -- an
    optional accelerator, not a setup requirement).

    Session scope so pytest runs it before any function-scoped
    setup_interfaces binds a VF or PF to vfio-pci, and nic_port_list
    depends on it for the same reason: on a host's first call,
    Nicctl.bind_dma()'s one-time vfio_pci reload (to lift Intel DSA's
    denylist) detaches every device already bound to it, DSA or not.

    Kept apart from nic_port_list so tests that never use a session VF pool
    (single-host setup_interfaces tests, NICs without SR-IOV such as i225)
    get the DMA default without also running VF setup.
    """
    for host in hosts.values():
        nicctl = Nicctl(get_host_mtl_path(host, default=mtl_path), host)
        host.dma_device = nicctl.bind_dma(host.network_interfaces[0].pci_address.lspci)


@pytest.fixture(scope="session")
def nic_port_list(hosts: dict, mtl_path, test_config, host_dma_devices) -> None:
    # Default session-pool size. Tests rarely need more than 6 VFs at once;
    # we cap at the PF's ``sriov_totalvfs`` so a host that exposes only 2
    # VFs per PF still gets a pool of 2 (instead of nicctl creating 2 and
    # silently mismatching the requested 6, which forces every test back
    # onto the legacy create_vf/disable_vf path).
    DEFAULT_POOL_SIZE = 6

    def _pool_size(host, pf_index: int) -> int:
        try:
            pci = host.network_interfaces[pf_index].pci_address.lspci
            res = host.connection.execute_command(
                f"cat /sys/bus/pci/devices/{pci}/sriov_totalvfs",
                shell=True,
                timeout=5,
                expected_return_codes=None,
            )
            total = int((res.stdout or "0").strip() or 0)
            return min(DEFAULT_POOL_SIZE, total) if total > 0 else DEFAULT_POOL_SIZE
        except Exception:
            return DEFAULT_POOL_SIZE

    for host in hosts.values():
        check_hugepages(host)

        # Use per-host MTL path from topology extra_info, fall back to
        # the global mtl_path fixture.
        host_path = get_host_mtl_path(host, default=mtl_path)
        nicctl = Nicctl(host_path, host)

        # Primary port (interface_index 0) - always required
        if int(host.network_interfaces[0].virtualization.get_current_vfs()) == 0:
            nicctl.create_vfs(
                host.network_interfaces[0].pci_address.lspci,
                num_of_vfs=_pool_size(host, 0),
            )
        vfs = nicctl.vfio_list(host.network_interfaces[0].pci_address.lspci)
        # Store VFs on the host object for later use
        host.vfs = vfs
        logger.info(f"Host {host.name}: primary port VF pool ({len(vfs)}): {vfs}")
        ensure_pf_up(host, host.network_interfaces[0].pci_address.lspci)

        # Redundant port (interface_index 1) - optional, for redundant mode.
        # In multi-host setups with capture enabled, the 2nd PF may be
        # selected for netsniff-ng packet capture.  Creating VFs on a
        # PF that netsniff-ng needs would break capturing, so we skip
        # redundant VF creation when the 2nd PF is the capture target.
        host.vfs_r = []  # Initialize empty redundant VF list
        capture_enabled = test_config.get("capture_cfg", {}).get("enable", False)
        is_multi_host = len(hosts) > 1
        skip_redundant = capture_enabled and is_multi_host
        if len(host.network_interfaces) > 1 and not skip_redundant:
            try:
                if (
                    int(host.network_interfaces[1].virtualization.get_current_vfs())
                    == 0
                ):
                    nicctl.create_vfs(
                        host.network_interfaces[1].pci_address.lspci,
                        num_of_vfs=_pool_size(host, 1),
                    )
                vfs_r = nicctl.vfio_list(host.network_interfaces[1].pci_address.lspci)
                host.vfs_r = vfs_r
                ensure_pf_up(host, host.network_interfaces[1].pci_address.lspci)
                logger.info(
                    f"Host {host.name}: redundant port VF pool ({len(vfs_r)}): {vfs_r}"
                )
            except Exception as e:
                logger.warning(
                    f"Host {host.name}: could not setup redundant port VFs: {e}"
                )


@pytest.fixture(scope="function")
def setup_interfaces(request, hosts, test_config, mtl_path):
    host_mtl_paths = {
        h.name: get_host_mtl_path(h, default=mtl_path) for h in hosts.values()
    }
    capture_pci = None
    capture_host_name = None
    capture_cfg = test_config.get("capture_cfg", {})
    if capture_cfg.get("enable"):
        capture_host = _select_capture_host(hosts)
        capture_nic = _select_sniff_interface(
            capture_host, _sniff_cfg(request, capture_cfg), single_host=len(hosts) == 1
        )
        capture_pci = str(capture_nic.pci_address.lspci)
        capture_host_name = capture_host.name
    interface_setup = InterfaceSetup(
        hosts,
        mtl_path,
        host_mtl_paths,
        capture_pci=capture_pci,
        capture_host_name=capture_host_name,
    )
    yield interface_setup
    interface_setup.cleanup()


@pytest.fixture(scope="session")
def test_time(test_config: dict) -> int:
    test_time = test_config.get("test_time", 30)
    return test_time


@pytest.fixture(scope="session")
def num_sessions(request) -> int | None:
    """Return the --num_sessions value (fixed session count) or None for binary search."""
    return request.config.getoption("--num_sessions", default=None)


@pytest.fixture(scope="session")
def sch_quota(request) -> int | None:
    """Return the --sch_quota value (scheduler session quota override) or None."""
    return request.config.getoption("--sch_quota", default=None)


@pytest.fixture(scope="session")
def perf_compliance(request) -> bool:
    """Return whether --perf_compliance asks a non-redundant sweep for EBU LIST's
    verdict."""
    return request.config.getoption("--perf_compliance")


@pytest.fixture(scope="session")
def sut_app_args(request) -> str | None:
    """Return the --sut_app_args value, shell-quoted per token, or None."""
    return request.config.getoption("--sut_app_args", default=None)


@pytest.fixture(autouse=True)
def delay_between_tests(test_config: dict, hosts):
    """Inter-test pause that scales with actual VFIO release time.

    Original implementation slept a fixed ``delay_between_tests`` (default 3s)
    to let DPDK release ``/dev/vfio/<group>`` after SIGTERM. In practice the
    fds are usually released within a few hundred milliseconds; the 3 s sleep
    is a worst-case worst-case. We replace it with an active poll: sleep is
    capped by the configured value but exits early once VFIO is idle on every
    host. ``time_sleep == 0`` disables the wait entirely.
    """
    time_sleep = test_config.get("delay_between_tests", 3)
    if time_sleep <= 0:
        yield
        return

    deadline = time.monotonic() + time_sleep
    poll_interval = 0.1
    while time.monotonic() < deadline:
        all_idle = True
        for host in hosts.values():
            try:
                res = host.connection.execute_command(
                    "ls /dev/vfio/ 2>/dev/null "
                    "| grep -E '^[0-9]+$' "
                    "| xargs -I{} fuser /dev/vfio/{} 2>/dev/null "
                    "| tr -d ' \\n' | wc -c",
                    shell=True,
                    timeout=2,
                    expected_return_codes=None,
                )
                if (res.stdout or "0").strip() != "0":
                    all_idle = False
                    break
            except Exception:
                # Probe failed — fall back to fixed sleep behaviour.
                all_idle = False
                break
        if all_idle:
            break
        time.sleep(poll_interval)

    # Clean up lingering virtio_user kernel interfaces left by the previous
    # RxTxApp process. The VFIO fd check above confirms DPDK released its
    # device, but the kernel vhost-net/virtio_user interface can linger ~1-2s
    # longer, causing the next process's rte_eal_hotplug_add to race/fail.
    for host in hosts.values():
        try:
            host.connection.execute_command(
                f"ip link show virtio_user0 &>/dev/null && {as_root('ip link delete virtio_user0')}; "
                f"ip link show virtio_user1 &>/dev/null && {as_root('ip link delete virtio_user1')}; "
                "true",
                shell=True,
                timeout=5,
                expected_return_codes=None,
            )
        except Exception:
            pass
    yield


@pytest.fixture
def prepare_ramdisk(hosts, test_config):
    ramdisk_cfg = test_config.get("ramdisk", {})
    capture_cfg = test_config.get("capture_cfg", {})
    pcap_dir = ramdisk_cfg.get("pcap_dir", "/home/pcap_files")
    tmpfs_size_gib = ramdisk_cfg.get("tmpfs_size_gib", "768")

    ramdisks = []
    if capture_cfg.get("enable", False):
        ramdisks = [
            Ramdisk(host=host, mount_point=pcap_dir, size_gib=tmpfs_size_gib)
            for host in hosts.values()
        ]
        for ramdisk in ramdisks:
            ramdisk.mount()
    yield
    for ramdisk in ramdisks:
        ramdisk.unmount()


@pytest.fixture(scope="session")
def media_ramdisk(hosts, test_config):
    ramdisk_config = test_config.get("ramdisk", {}).get("media", {})
    ramdisk_mountpoint = ramdisk_config.get("mountpoint", "/mnt/ramdisk/media")
    ramdisk_size_gib = ramdisk_config.get("size_gib", 32)
    ramdisks = [
        Ramdisk(host=host, mount_point=ramdisk_mountpoint, size_gib=ramdisk_size_gib)
        for host in hosts.values()
    ]
    for ramdisk in ramdisks:
        ramdisk.mount()
    yield
    for ramdisk in ramdisks:
        ramdisk.unmount()


"""Fixture that copies requested media files into the media ramdisk for each test host.

When `request.param` is provided, the referenced media file is copied from the
configured media library into the RAM disk (creating the RAM disk entry, if
needed) for every host before the test runs, and automatically removed
afterward. If no `request.param` is supplied, the fixture simply yields the
RAM disk mount path without staging any file.

Args:
    media_ramdisk: Pytest fixture ensuring the media RAM disk is available.
    request: Pytest request object; `request.param` describes the media file to copy.
    hosts: Mapping of host identifiers to connection objects used to run shell commands.
    test_config: Dictionary containing test configuration (media paths, RAM disk mount point).

Yields:
    Tuple[dict | None, str]: `(media_file_info, ramdisk_path)` where `media_file_info`
    is the metadata for the staged file, or `None` if no media file was requested,
    and `ramdisk_path` is either the staged file path or the mount path alone when
    no file is staged.
"""


class OutputFileTracker:
    """Helper class to track and clean up output files created during tests."""

    def __init__(self, hosts):
        self._hosts = hosts
        self._files: list[str] = []

    def register(self, file_path: str) -> str:
        """Register an output file for automatic cleanup. Returns the path for convenience."""
        self._files.append(file_path)
        return file_path

    def cleanup(self):
        """Remove all registered output files from all hosts."""
        for file_path in self._files:
            for host in self._hosts.values():
                cmd = f"rm -f {file_path}"
                try:
                    host.connection.execute_command(cmd)
                except ConnectionCalledProcessError as e:
                    logging.log(
                        level=logging.WARNING,
                        msg=f"Failed to remove output file {file_path}: {e}",
                    )
        self._files.clear()


@pytest.fixture(scope="function")
def output_files(hosts):
    """Fixture that provides automatic cleanup of output files created during tests.

    Usage:
        def test_example(output_files, ...):
            out_path = output_files.register("/path/to/output.file")
            # use out_path in your test
            # file will be automatically removed after test completes
    """
    tracker = OutputFileTracker(hosts)
    yield tracker
    tracker.cleanup()


@pytest.fixture(scope="function")
def media_file(media_ramdisk, request, hosts, test_config, output_files):
    media_file_info = getattr(request, "param", None)

    ramdisk_config = test_config.get("ramdisk", {}).get("media", {})
    ramdisk_mountpoint = ramdisk_config.get("mountpoint", "/mnt/ramdisk/media")
    # Global fallback — only used when topology extra_info has no media_path
    default_media_path = test_config.get("media_path", "/mnt/media")

    # simple path where no media file is needed (e.g., generated files)
    if media_file_info is None:
        yield media_file_info, ramdisk_mountpoint
        return

    ramdisk_media_file_path = output_files.register(
        os.path.join(ramdisk_mountpoint, media_file_info["filename"])
    )

    for host in hosts.values():
        # Per-host media_path from topology extra_info, fall back to test_config
        media_path = get_host_media_path(host, default=default_media_path)
        src_media_file_path = os.path.join(media_path, media_file_info["filename"])
        # A missing asset fails the case's setup (ERROR), never skips it: a skip
        # goes unnoticed, and hid 105 nightly cases for weeks.
        probe = host.connection.execute_command(
            f"test -f {src_media_file_path}", expected_return_codes=None
        )
        if probe.return_code != 0:
            pytest.fail(
                f"Media file not present on {host}: {src_media_file_path}",
                pytrace=False,
            )
        cmd = f"cp {src_media_file_path} {ramdisk_media_file_path}"
        try:
            host.connection.execute_command(cmd)
        except ConnectionCalledProcessError as e:
            pytest.fail(
                f"Media file copy failed on {host}: {cmd}\n"
                f"Verify that '{src_media_file_path}' exists on the host.\n"
                f"Set 'media_path' in topology extra_info for this host.\n"
                f"Error: {e}"
            )

    yield media_file_info, ramdisk_media_file_path


@pytest.fixture(scope="session", autouse=True)
def mtl_manager(hosts):
    """
    Automatically start MtlManager on all hosts at the beginning of the test session,
    and stop it at the end.
    """
    managers = {}
    for host in hosts.values():
        host_mtl_path = get_host_mtl_path(host)
        mgr = MtlManager(host, mtl_path=host_mtl_path)
        if not mgr.start():
            raise RuntimeError(f"Failed to start MtlManager on host {host.name}")
        managers[host.name] = mgr
    yield managers
    for mgr in managers.values():
        mgr.stop()


def _shard(value):
    """Parse ``K/N`` into the 1-based shard ``K`` of ``N``."""
    index, total = map(int, value.split("/"))
    if not 0 < index <= total:
        raise ValueError(value)
    return index, total


def pytest_addoption(parser):
    parser.addoption(
        "--keep", help="keep result media files: all, failed, none (default)"
    )
    parser.addoption(
        "--dmesg", help="method of dmesg gathering: clear (dmesg -C), keep (default)"
    )
    parser.addoption("--media", help="path to media asset (default /mnt/media)")
    parser.addoption(
        "--build", help="path to build (default ../Media-Transport-Library)"
    )
    parser.addoption("--nic", help="list of PCI IDs of network devices")
    parser.addoption("--dma", help="list of PCI IDs of DMA devices")
    parser.addoption("--time", help="seconds to run every test (default=15)")
    # tests/dual/performance/test_perf_compare.py, mtl_engine/perf_compare/compare.py,
    # doc/development/perf_compare.md
    for name, kind, default, text in (
        ("slots", str, None, "build trees of instance A and B, comma-separated"),
        ("labels", str, "A,B", "names of instance A and B in the report"),
        ("args_a", str, "", "extra RxTxApp arguments of instance A"),
        ("args_b", str, "", "extra RxTxApp arguments of instance B"),
        ("sessions", int, 36, "sessions per instance"),
        ("rounds", int, 4, "rounds; A and B swap slots every round"),
        (
            "pixel_format",
            str,
            "none",
            "none, yuv422p10le, v210 or y210: the applications' frames, converted by MTL",
        ),
        ("dma", str, "none", "none, A, B or both: the builds whose RX uses a DSA"),
        ("codec", str, "none", "none (st20p) or jpegxs (st22p with JPEG XS)"),
        (
            "nics",
            str,
            "single",
            "single, split, redundant or whole: how they use the NICs",
        ),
    ):
        parser.addoption(
            f"--perf_compare_{name}", type=kind, default=default, help=text
        )
    for role in ("rx", "tx"):
        parser.addoption(
            f"--perf_compare_single_core_{role}",
            action="store_true",
            help=f"run the {role.upper()} instances on one scheduler each",
        )
    parser.addoption(
        "--perf_compare_compliance",
        action="store_true",
        help="after the rounds, have EBU LIST judge every stream of each build",
    )
    parser.addoption(
        "--num_sessions",
        type=int,
        default=None,
        help="Run a single iteration with exactly this many sessions "
        "(skip binary search). Example: --num_sessions 24",
    )
    parser.addoption(
        "--sch_quota",
        type=int,
        default=None,
        help="Override the scheduler session quota (sessions per scheduler). "
        "Lower quota = more cores; higher quota = fewer cores. "
        "Use 60 for minimal cores. Example: --sch_quota 60",
    )
    parser.addoption(
        "--perf_compliance",
        action="store_true",
        help="After a non-redundant performance sweep, have EBU LIST "
        "(test_config's ebu_server) judge the ST 2110-21 compliance of each stream "
        "that its TX sends at the maximum; in an RX sweep, that TX is the companion.",
    )
    parser.addoption(
        "--sut_app_args",
        default=None,
        # Quoted per token: the arguments reach a remote shell.
        type=lambda args: shlex.join(shlex.split(args)),
        help="Extra RxTxApp arguments for the measured app of a performance "
        "sweep. Example: --sut_app_args='--nb_rx_desc 1024 --rx_pool_data_size 1300'",
    )
    parser.addoption(
        "--shard",
        type=_shard,
        help="run only shard K of N of the selected tests, e.g. 2/4; the N "
        "shards together run every test once",
    )


@pytest.fixture(scope="session", autouse=True)
def log_session(request):
    add_logging_level("TESTCMD", TESTCMD_LVL)

    # Use performance log folder when running performance tests
    items = request.session.items
    is_perf = all("performance" in item.nodeid for item in items) if items else False
    log_folder = PERF_LOG_FOLDER if is_perf else LOG_FOLDER

    today = datetime.datetime.today()
    folder = today.strftime("%Y-%m-%dT%H:%M:%S")
    path = os.path.join(log_folder, folder)
    path_symlink = os.path.join(log_folder, "latest")
    try:
        os.remove(path_symlink)
    except FileNotFoundError:
        pass
    os.makedirs(path, exist_ok=True)
    os.symlink(folder, path_symlink)

    # Export the active log folder so log_case and readproc can use it
    os.environ["MTL_LOG_FOLDER"] = log_folder

    yield
    if os.path.exists("pytest.log"):
        shutil.copy("pytest.log", f"{log_folder}/latest/pytest.log")
    else:
        logging.warning("pytest.log not found, skipping copy")
    csv_write_report(f"{log_folder}/latest/report.csv")

    # Cleanup env var
    os.environ.pop("MTL_LOG_FOLDER", None)


@pytest.fixture(scope="session", autouse=True)
def collect_platform_config(hosts, log_session):
    """Collect SW/HW platform info from every host at session start.

    Runs SSH commands on each host to gather OS, kernel, CPU, memory, NIC,
    driver versions, etc. and saves per-host files as
    ``<hostname>_platform_config.json`` in the log folder.  Also writes a
    legacy ``platform_config.json`` (from the SUT) for backward compat.
    The performance report generator picks these files up automatically.
    """
    log_folder = os.environ.get("MTL_LOG_FOLDER")
    if not log_folder:
        return

    latest_path = os.path.join(log_folder, "latest")
    if not os.path.isdir(latest_path):
        return

    host_list = list(hosts.values())
    if not host_list:
        return

    for host in host_list:
        try:
            config = collect_platform_info(host)
            for save_dir in (latest_path, log_folder):
                os.makedirs(save_dir, exist_ok=True)
                per_host_path = os.path.join(
                    save_dir, f"{host.name}_platform_config.json"
                )
                with open(per_host_path, "w") as f:
                    json.dump(config, f, indent=4)
                if is_host_sut(host):
                    legacy_path = os.path.join(save_dir, "platform_config.json")
                    with open(legacy_path, "w") as f:
                        json.dump(config, f, indent=4)
        except Exception as e:
            logger.warning(f"Failed to collect platform info from {host.name}: {e}")


@pytest.fixture(scope="function")
def pcap_capture(
    request, media_file, test_config, hosts, mtl_path, ptp_sync, prepare_ramdisk
):
    """Fixture for capturing pcap files and running the EBU compliance verdict.

    Yields a :class:`~mtl_engine.pcap_compliance.ComplianceSession` (or
    :data:`~mtl_engine.pcap_compliance.NO_COMPLIANCE` when capture is
    disabled/skipped) -- the single entry point for the whole capture +
    compliance lifecycle. Tests pass it to ``execute_test(compliance=...)``;
    everything else (arming the capture, running the EBU verdict, enforcing
    it was actually dispatched) lives on the session object.

    Note: This fixture depends on prepare_ramdisk to ensure proper cleanup order.
    The capturer process must be stopped BEFORE the ramdisk is unmounted,
    otherwise the unmount will fail with 'device busy'.

    Capture uses netsniff-ng with hardware (on-wire) RX timestamps in the
    nanosecond pcap format, so RX interrupt coalescing cannot smear ST 2110-21
    packet spacing. Those timestamps come from the NIC PHC, which is disciplined
    to TAI (the RTP media timescale) for the capture window (phc_sync) for the
    absolute-offset check.
    """
    capture_cfg = test_config.get("capture_cfg", {}) or {}
    session = NO_COMPLIANCE
    sync_phc = False
    phc_sync_active = False
    phc_sync_host = None
    yielded = False
    # Compliance is REQUIRED by default for any test that requests this
    # fixture -- capture_cfg.enable absent or true both mean "on". The only
    # way to opt out via config is an explicit `capture_cfg.enable: false` (a
    # deliberate operator choice, not the absence of setup); tests can also
    # opt out at runtime via ``pcap_capture.skip(reason)``.
    capture_disabled = capture_cfg.get("enable") is False

    # Media the EBU LIST analyser cannot judge: there is no verdict to read, so
    # recording the capture is pointless too. mtl_engine.pcap_compliance is the
    # single place these exclusions and their reasons live -- a test that sends
    # other media than its media_file reaches the same list through
    # pcap_capture.skip(unparsable_reason(...)), as test_st20p_fps does.
    unparsable = unparsable_reason(media_file[0] if media_file else None)
    if unparsable:
        logger.info("Disabling PCAP capture and compliance check: %s", unparsable)

    skip_capture = capture_disabled or bool(unparsable)
    if not skip_capture:
        host = _select_capture_host(hosts)
        is_single_host = len(hosts) == 1
        media_file_info, _ = media_file
        test_name = request.node.name
        if "frames_number" not in capture_cfg and "capture_time" not in capture_cfg:
            if media_file_info is None:
                capture_cfg.setdefault("capture_time", FRAMES_CAPTURE)
            else:
                capture_cfg["packets_number"] = (
                    FRAMES_CAPTURE * calculate_packets_per_frame(media_file_info)
                )
                logger.info(
                    f"Capture {capture_cfg['packets_number']} packets for {FRAMES_CAPTURE} frames"
                )
        elif "frames_number" in capture_cfg:
            if media_file_info is None:
                capture_cfg.setdefault("capture_time", FRAMES_CAPTURE)
            else:
                capture_cfg["packets_number"] = capture_cfg[
                    "frames_number"
                ] * calculate_packets_per_frame(media_file_info)
                logger.info(
                    f"Capture {capture_cfg['packets_number']} packets for {capture_cfg['frames_number']} frames"
                )
        capture_iface = _select_sniff_interface_name(
            host, _sniff_cfg(request, capture_cfg), single_host=is_single_host
        )
        capturer = NetsniffRecorder(
            host=host,
            test_name=test_name,
            pcap_dir=capture_cfg.get("pcap_dir", "/tmp"),
            interface=capture_iface,
            silent=capture_cfg.get("silent", True),
            packets_capture=capture_cfg.get("packets_number", None),
            capture_time=capture_cfg.get("capture_time", None),
        )
        session = ComplianceSession(
            recorder=capturer,
            ebu_server=test_config.get("ebu_server", {}),
            mtl_path=mtl_path,
            node_id=request.node.nodeid,
            allow_wide=request.node.get_closest_marker("allow_wide_compliance")
            is not None,
        )
        # netsniff-ng captures with NIC hardware (on-wire) RX timestamps, which
        # are immune to RX interrupt coalescing (correct ST 2110-21 Cinst/VRX).
        # Those timestamps come from the NIC PHC, so discipline it to the system
        # clock for the absolute-offset check. Skip when MTL itself paces from
        # the NIC PHC (Remedy B: set capture_cfg.phc_sync=false alongside
        # enable_ptp), because then the PHC is the shared reference, not wall
        # time.  Also skip for @pytest.mark.ptp tests, for the same reason: MTL's
        # internal PTP owns this PHC there, and phc2sys steering it towards the
        # system clock would leave the pcap on a different timescale from the RTP
        # timestamps -- see :func:`ptp_sync`.
        ptp_marked = request.node.get_closest_marker("ptp") is not None
        sync_phc = capture_cfg.get("phc_sync", True) and not ptp_marked
    try:
        if sync_phc:
            # This raises when the PHC will not discipline, and it runs inside
            # the try so that teardown still closes the session already built.
            _start_capture_phc_sync(host, capture_iface)
            phc_sync_active = True
            phc_sync_host = host
        yielded = True
        yield session
    finally:
        if phc_sync_active and phc_sync_host is not None:
            _reap_ptp_daemons(phc_sync_host, patterns=("phc2sys",))

        # session.close() stops the capture and, for a real session (not
        # NO_COMPLIANCE), enforces that evaluate()/skip() ran during the call
        # phase -- the real upload/poll/verdict already happened there; this
        # only catches a test that requested the fixture but never dispatched
        # it at all. A test that already failed never got that far, so
        # enforcing there would only bury the real failure.
        #
        # `yielded` is the same rule for a raise *before* the yield: that
        # unwinds this generator inline, before pytest builds a setup report,
        # so _phase_incomplete() sees an empty stash and cannot tell that the
        # fixture itself failed.
        session.close(enforce_dispatch=yielded and not _phase_incomplete(request))


@pytest.fixture(scope="function")
def media_integrity(request):
    """Fixture for post-run RX/TX content-integrity checking (video or audio).

    Yields a :class:`~mtl_engine.integrity_session.IntegritySession`. Tests
    pass it to ``execute_test(integrity=media_integrity)``; the session
    picks ``FileVideoIntegrityRunner`` or ``FileAudioIntegrityRunner``
    (whichever the app's ``session_type`` selects) against the app's own
    tracked ``output_file``/``input_file`` right before
    ``Application._cleanup_output_files()`` removes the RX file -- so no
    ``keep_output=True`` is needed just to survive to this check.
    """
    session = IntegritySession()
    yield session
    # session.close() enforces that evaluate()/skip() ran during the call
    # phase -- catches a test that requested the fixture but never
    # dispatched it at all, and stays quiet when the test already failed
    # before the check could run.
    session.close(enforce_dispatch=not _phase_incomplete(request))


@pytest.fixture(scope="function", autouse=True)
def log_case(request, caplog: pytest.LogCaptureFixture):
    log_folder = os.environ.get("MTL_LOG_FOLDER", LOG_FOLDER)
    case_id = request.node.nodeid
    case_folder = os.path.dirname(case_id)
    os.makedirs(os.path.join(log_folder, "latest", case_folder), exist_ok=True)
    logfile = os.path.abspath(os.path.join(log_folder, "latest", f"{case_id}.log"))
    fh = logging.FileHandler(logfile)
    formatter = request.session.config.pluginmanager.get_plugin(
        "logging-plugin"
    ).formatter
    format = AmberLogFormatter(formatter)
    fh.setFormatter(format)
    fh.setLevel(logging.DEBUG)
    logger = logging.getLogger()
    logger.addHandler(fh)
    clear_result_log()
    clear_issue()
    yield
    report = request.node.stash[phase_report_key]

    def fail_test(stage):
        logger.log(level=TEST_FAIL, msg=f"{stage} failed for {case_id}")
        return "Fail"

    if report["setup"].failed:
        result = fail_test("Setup")
    elif ("call" not in report) or report["call"].failed:
        compliance = get_compliance_result(case_id)
        stage = "Compliance" if compliance == "Fail" else "Test"
        result = fail_test(stage)
    elif report["call"].passed:
        compliance = get_compliance_result(case_id)
        if compliance == "Fail":
            result = fail_test("Compliance")
        else:
            logger.log(level=TEST_PASS, msg=f"Test passed for {case_id}")
            result = "Pass"
    else:
        logger.log(level=TEST_INFO, msg=f"Test skipped for {case_id}")
        result = "Skip"

    logger.removeHandler(fh)

    commands = []
    for record in caplog.get_records("call"):
        if record.levelno == TESTCMD_LVL:
            commands.append(record.message)

    csv_add_test(
        test_case=case_id,
        commands="\n".join(commands),
        result=result,
        issue=get_issue(),
        result_note=get_result_note(),
    )

    clear_result_note()


@pytest.fixture(scope="session", autouse=True)
def init_ip_address_pools(test_config: dict[Any, Any]) -> None:
    session_id = int(test_config["session_id"])
    ip_pools.init(session_id=session_id)


@pytest.fixture(params=["rxtxapp"])
def application() -> RxTxApp:
    """Application handle used by refactored tests.

    Currently returns an :class:`RxTxApp` adapter. The fixture name is
    deliberately application-agnostic so individual test modules can later
    parametrise over alternative framework adapters (FFmpeg, GStreamer)
    without churning every signature.

    The param puts ``|application = rxtxapp|`` in the test id, which the
    nightly report groups results by. It is function-scoped because a
    session-scoped param makes pytest regroup tests across modules.
    """
    return RxTxApp(RXTXAPP_PATH)


@pytest.fixture(scope="session")
def ffmpeg_app() -> FFmpeg:
    """FFmpeg adapter used by refactored ``tests/single/ffmpeg/`` tests."""
    return FFmpeg(FFMPEG_PATH)


def pytest_collection_modifyitems(config, items):
    """Add ``base_performance`` marker to 1080p / 59fps combinations.

    With ``--shard``, also deselect the tests of the other shards.
    """
    mark = pytest.mark.base_performance
    for item in items:
        if "1080p" in item.nodeid and "59fps" in item.nodeid:
            item.add_marker(mark)
    shard = config.getoption("--shard")
    if shard:
        index, total = shard
        kept, deselected = [], []
        for item in items:
            # crc32, not hash(): str hashes differ per process, and the shards
            # of a run must agree on where each test goes.
            if zlib.crc32(item.nodeid.encode()) % total == index - 1:
                kept.append(item)
            else:
                deselected.append(item)
        config.hook.pytest_deselected(items=deselected)
        items[:] = kept
    # perf-compare runs only on the builds it is given, and is no skip in other runs
    if not config.getoption("--perf_compare_slots"):
        off = [item for item in items if item.get_closest_marker("perf_compare")]
        config.hook.pytest_deselected(items=off)
        items[:] = [item for item in items if item not in off]


def pytest_collection_finish(session):
    """Refuse more than one perf-compare case left after -k and -m.

    Each writes the run's one report. pytest_collection_modifyitems runs before -k.
    """
    if sum(1 for item in session.items if item.get_closest_marker("perf_compare")) > 1:
        raise pytest.UsageError("one perf-compare case per run: select it with -k")


# ---------------------------------------------------------------------------
# Session-level hardware state guardrails
# ---------------------------------------------------------------------------
# Rationale: even with graceful stop_process + nicctl timeouts + PCI reset
# escape hatch, a previous pytest session that died abnormally (CI runner
# killed, kernel panic, operator Ctrl-C) can leave leftover RxTxApp processes
# holding VFIO fds and/or stale hugepage mappings. A new session that inherits
# that state will hang on its very first setup. This fixture wipes known
# leftovers before any test runs and again after the last test, keeping runs
# hermetic without killing any test on timeout.


def _reset_host_state(host, mtl_path: str) -> None:
    """Best-effort cleanup of MTL leftovers on a single host.

    Raises when isolate.sh --sweep cannot run or fails, unless the account
    gets no root: a CPU partition left behind would skew every later test.
    """
    try:
        kill_stale_processes(host)
    except Exception as e:  # pragma: no cover — best-effort
        logger.debug("kill_stale_processes failed: %s", e)
    try:
        host.connection.execute_command(
            "rm -f /dev/hugepages/rtemap_* 2>/dev/null; true",
            shell=True,
            timeout=10,
            expected_return_codes=None,
        )
    except Exception as e:  # pragma: no cover
        logger.debug("hugepage cleanup failed: %s", e)
    # Capture drop rules a killed session left (NetsniffRecorder._drop_after_tap).
    try:
        sweep_drops = [
            as_root(
                f"tc filter del dev {nic.name} ingress pref {DROP_AFTER_TAP_PREF} 2>/dev/null"
            )
            for nic in host.network_interfaces
        ]
        host.connection.execute_command(
            "; ".join(sweep_drops + ["true"]),
            shell=True,
            timeout=10,
            expected_return_codes=None,
        )
    except Exception as e:  # pragma: no cover
        logger.debug("capture drop rule cleanup failed: %s", e)
    res = host.connection.execute_command(
        as_root(f"{mtl_path}/{ISOLATE_SH} --sweep", prompt=False),
        shell=True,
        timeout=30,
        stderr_to_stdout=True,
        expected_return_codes=None,
    )
    output = (res.stdout or "").strip()
    if res.return_code == 0:
        if output:
            logger.info("isolate.sh --sweep on %s:\n%s", host.name, output)
    elif "isolate.sh: ERROR" not in output and output.startswith(REFUSED):
        logger.warning("isolate.sh --sweep not run on %s: %s", host.name, output)
    else:
        raise RuntimeError(
            f"isolate.sh --sweep failed on {host.name} (rc {res.return_code}): {output}"
        )


@pytest.fixture(scope="session", autouse=True)
def _ensure_clean_hw_state(hosts, mtl_path):
    """Guarantee a clean hardware state at session start and end.

    Runs before any test: kills stray RxTxApp/gtest processes that may
    still hold /dev/vfio/<group> open from a previous aborted run, and
    wipes stale DPDK hugepage mappings. The next session's start hook will
    repeat the work, so we deliberately do **not** run it again at session
    teardown — that just adds wall-clock for no observable benefit. Errors
    are logged but never propagated, except a failing isolate.sh sweep.
    """
    for host in hosts.values():
        _reset_host_state(host, get_host_mtl_path(host, default=mtl_path))
    yield


@pytest.fixture(scope="session")
def app_factory(mtl_path, hosts, host_dma_devices):
    """Return a factory that creates framework adapter instances.

    Usage: app = app_factory("ffmpeg") or app = app_factory("rxtxapp")
    """
    # host_dma_devices sets host.dma_device; depending on it guarantees that
    # already happened. Single-host only: every app this factory returns gets
    # host #1's dma_dev, wrong for a future dual-host DMA test's rx_app --
    # none exists yet to need per-host values.
    host = list(hosts.values())[0]
    dma_dev = getattr(host, "dma_device", None)

    def factory(application: str):
        if application == "rxtxapp":
            app = RxTxApp(
                app_path=os.path.join(mtl_path, RXTXAPP_PATH.removeprefix("./"))
            )
            app._default_dma_dev = dma_dev
            return app
        elif application == "ffmpeg":
            app = FFmpeg(
                app_path=os.path.join(mtl_path, FFMPEG_PATH.removeprefix("./"))
            )
            app._default_dma_dev = dma_dev
            return app
        elif application == "gstreamer":
            # gst-launch-1.0 is the system binary; only the plugin is in-tree.
            app = GStreamer()
            app._default_dma_dev = dma_dev
            return app
        else:
            raise ValueError(f"Unknown application: {application}")

    return factory
