# SPDX-License-Identifier: BSD-3-Clause
# Copyright 2025 Intel Corporation
import datetime
import logging
import math
import os
import re
from time import monotonic, sleep

from mfd_connect.exceptions import (
    ConnectionCalledProcessError,
    RemoteProcessInvalidState,
    RemoteProcessTimeoutExpired,
    SSHRemoteProcessEndException,
)
from mtl_engine.root_steps import as_root

logger = logging.getLogger(__name__)
STARTUP_WAIT = 2  # Default wait time after starting the process
TRAFFIC_WAIT_SEC = 20  # Longest wait for the first packet of the stream
TRAFFIC_SETTLE_SEC = 2  # Wait after a first packet that came late
_REAP_GRACE_SEC = 0.3  # Grace period between SIGTERM and SIGKILL for the capture

_PCAP_HEADER_BYTES = 24  # written when netsniff-ng opens the file, before any packet
DROP_AFTER_TAP_PREF = 2110  # tc filter preference of the capture's drop rules
_DST_IP_RE = re.compile(r"\bdst (\d+)\.(\d+)\.(\d+)\.(\d+)\b")

# pgroup size (octets) and coverage (pixels) per sampling system and bit depth,
# from SMPTE ST 2110-20:2022 tables 1 (4:4:4), 2 (4:2:2) and 3 (4:2:0). Keyed by
# the MTL transport-format name used in mtl_engine.media_files ("format").
# RGB/XYZ/ICtCp share the 4:4:4 geometry, so they map onto the same rows.
_PGROUP_444 = {8: (3, 1), 10: (15, 4), 12: (9, 2), 16: (6, 1)}
_PGROUPS = {
    "YUV_422": {8: (4, 2), 10: (5, 2), 12: (6, 2), 16: (8, 2)},
    "YUV_420": {8: (6, 4), 10: (15, 8), 12: (9, 4)},
    "YUV_444": _PGROUP_444,
    "RGB": _PGROUP_444,
}
_DEFAULT_PGROUP = (5, 2)  # 4:2:2 10-bit
_BPM_PAYLOAD_SIZE = 1260  # ST_VIDEO_BPM_SIZE in lib/src/st2110/st_header.h
_RING_BYTES_PER_PACKET = 2048
_MIN_RING_MIB = 64


def _pgroup_for(transport_format: str | None) -> tuple[int, int]:
    """Return ``(pgroup_size, pgroup_coverage)`` for an MTL transport format.

    Falls back to the 4:2:2 10-bit pgroup for unknown/absent formats so callers
    keep the historical behaviour rather than crashing.
    """
    if not transport_format:
        return _DEFAULT_PGROUP
    sampling, _, depth_field = transport_format.rpartition("_")
    try:
        depth = int(depth_field.removesuffix("bit"))
    except ValueError:
        return _DEFAULT_PGROUP
    return _PGROUPS.get(sampling, {}).get(depth, _DEFAULT_PGROUP)


def calculate_packets_per_frame(media_file_info, mtu: int = 1500) -> int:
    # Simplified calculation for the number of packets per frame: how many
    # whole pgroups fit in one packet payload, and therefore how many packets
    # a full frame of pixels needs. Audio formats assume 1 packet per 1ms.
    packets = 1000
    if not media_file_info:
        raise ValueError("Missing media file info; cannot calculate packets per frame.")
    if "width" in media_file_info and "height" in media_file_info:
        # A wrong pgroup here under-counts packets for the denser samplings
        # (4:4:4 10-bit needs ~3x the packets of 4:2:2 10-bit), which truncates
        # the capture to a fraction of a frame and makes EBU LIST report the
        # stream as "unknown media_type" instead of analysing it.
        pgroupsize, pgroupcoverage = _pgroup_for(media_file_info.get("format"))
        headersize = 74  # Ethernet + IP + UDP + RTP headers
        packets = 1 + int(
            (media_file_info["width"] * media_file_info["height"])
            / (int((mtu - headersize) / pgroupsize) * pgroupcoverage)
        )
        # MTL's default packing is BPM, which uses a fixed 1260-octet payload
        # (ST_VIDEO_BPM_SIZE) rather than filling the MTU, so it needs more
        # packets per frame than the estimate above. Under-capturing truncates
        # the frame and makes EBU LIST misjudge (or fail to classify) the
        # stream, so size the capture for the larger of the two.
        frame_size = (
            media_file_info["width"]
            * media_file_info["height"]
            // pgroupcoverage
            * pgroupsize
        )
        packets = max(packets, math.ceil(frame_size / _BPM_PAYLOAD_SIZE))
    return packets


def _ring_size_mib(packets_capture: int) -> int:
    """RX ring size for ``netsniff-ng --ring-size`` on a counted capture.

    netsniff-ng's default ring is two seconds of line rate -- 23.3 GiB on a
    100 GbE port -- taken from kernel memory at start. On a runner that keeps
    most of its RAM as hugepages, that ring drives the host into direct reclaim
    and swap for seconds, and the receiver under test drops frames. The ring
    holds the whole capture instead, at <= 2 KiB per MTU-sized packet with its
    TPACKET_V3 header, so a video capture cannot overflow however late
    netsniff-ng drains it. The floor is for low-rate streams, whose ring blocks
    the kernel hands over part-filled when the block timeout expires.
    """
    ring_bytes = packets_capture * _RING_BYTES_PER_PACKET
    return max(_MIN_RING_MIB, math.ceil(ring_bytes / 2**20))


class NetsniffRecorder:
    """
    Class to handle the recording of network traffic using netsniff-ng.

    Captures with hardware (on-wire) RX timestamps in nanosecond pcap format
    for accurate ST 2110-21 timing (see the ``-T`` flag in ``start``).

    Attributes:
        host: Host object containing connection and network interfaces.
        test_name (str): Name for the capture session (used for file naming).
        pcap_dir (str): Directory to store the pcap files.
        interface: Network interface to capture traffic on.
        interface_index (int): Index of the network interface if not specified by interface.
        silent (bool): Whether to run netsniff-ng in silent mode (no stdout) (default: True).
        capture_filter (str): Optional filter to apply to the capture. (default: None)
    """

    def __init__(
        self,
        host,
        test_name: str,
        pcap_dir: str,
        interface=None,
        interface_index: int = 0,
        silent: bool = True,
        capture_filter: str | None = None,
        packets_capture: int | None = None,
        capture_time: int = 0,
    ):
        self.host = host
        self.test_name = test_name
        self.pcap_dir = pcap_dir
        self.pcap_file = None
        if interface is not None:
            self.interface = interface
        else:
            self.interface = self.host.network_interfaces[interface_index].name
        self.netsniff_process = None
        self.silent = silent
        self.capture_filter = capture_filter
        self.packets_capture = packets_capture
        self.capture_time = capture_time
        self._promisc_was_off = False
        self._drop_rules = False
        self._clsact_added = False

    def _captured_any_packet(self, connection) -> bool:
        """True if the capture file already holds at least one packet.

        A ``--num`` capture can be over before ``start()`` gets to check whether
        the process is alive: the 65832 packets of a 4-frame 4K/119.88 capture
        arrive in 33 ms, well inside the round trip that polls it. So "not
        running" means "already finished" as often as it means "failed to start",
        and the two differ only by whether a pcap exists -- netsniff-ng writes
        the file header on open, so a capture that ran is strictly larger.
        """
        res = connection.execute_command(
            f"stat -c %s '{self.pcap_file}' 2>/dev/null || echo 0",
            expected_return_codes=None,
        )
        try:
            return int((res.stdout or "0").strip()) > _PCAP_HEADER_BYTES
        except ValueError:
            return False

    @staticmethod
    def _sanitize_filename_component(value: str, *, max_len: int = 64) -> str:
        cleaned = re.sub(r"[^A-Za-z0-9._-]+", "-", (value or "").strip())
        cleaned = cleaned.strip("-._")
        if not cleaned:
            cleaned = "unknown"
        return cleaned[:max_len]

    def _get_remote_hostname(self) -> str:
        try:
            res = self.host.connection.execute_command("uname -n")
            hostname = (res.stdout or "").strip().splitlines()[0]
            if hostname:
                return hostname
        except Exception:
            pass
        return str(getattr(self.host, "name", "unknown"))

    def _build_pcap_path(self) -> str:
        hostname = self._sanitize_filename_component(self._get_remote_hostname())
        timestamp = datetime.datetime.now(datetime.timezone.utc).strftime(
            "%Y%m%dT%H%M%SZ"
        )
        job = (
            os.environ.get("MTL_GITHUB_WORKFLOW") or os.environ.get("GITHUB_JOB") or ""
        )
        job = self._sanitize_filename_component(job, max_len=96) if job else ""

        test = self._sanitize_filename_component(self.test_name, max_len=128)
        parts = [test, hostname, timestamp]
        if job:
            parts.append(job)
        filename = "__".join(parts) + ".pcap"
        return os.path.join(self.pcap_dir, filename)

    def start(self):
        """
        Starts the netsniff-ng
        """
        if not self.netsniff_process or not self.netsniff_process.running:
            connection = self.host.connection
            self._enable_promisc(connection)
            try:
                self._drop_after_tap(connection)
                self._wait_for_traffic(connection)
                self.pcap_file = self._build_pcap_path()
                # netsniff-ng needs privilege for two separate things: it raises
                # /proc/sys/net/core/{r,w}mem_max, and it opens a PF_PACKET
                # socket. Unprivileged it reports "Permission denied" for the
                # former and "Creation of PF socket failed" for the latter, and
                # then exits 0 -- so a capture over an SSH session running as an
                # ordinary lab user recorded nothing while looking like it had
                # worked. Root is the only option here:
                # file capabilities are not enough, because netsniff-ng also asks
                # for a realtime I/O priority, which needs CAP_SYS_ADMIN, and
                # granting that to a binary is no better than running it as root.
                cmd = [
                    "netsniff-ng",
                    "--silent" if self.silent else "",
                    "--in",
                    str(self.interface),
                    "--out",
                    f"'{self.pcap_file}'",
                    # Nanosecond, tcpdump/EBU-compatible pcap magic (0xa1b23c4d).
                    # netsniff-ng records hardware (on-wire) RX timestamps by
                    # default; the ns format preserves them at full resolution
                    # so RX interrupt coalescing cannot smear ST 2110-21 packet
                    # spacing (the usec default 0xa1b2c3d4 truncates them).
                    "-T",
                    "0xa1b23c4d",
                    (
                        f"--ring-size {_ring_size_mib(self.packets_capture)}MiB "
                        f"--num {self.packets_capture}"
                        if self.packets_capture is not None
                        else ""
                    ),
                    f'-f "{self.capture_filter}"' if self.capture_filter else "",
                ]
                command = as_root(" ".join(cmd))
                logger.info(f"Running command: {command}")
                self.netsniff_process = connection.start_process(
                    command, stderr_to_stdout=True
                )
                logger.info(f"PCAP file will be saved at: {self.pcap_file}")

                if not self.netsniff_process.running:
                    if self._captured_any_packet(connection):
                        logger.info("netsniff-ng already finished the capture.")
                        return True
                    err = self.netsniff_process.stdout_text
                    logger.error(f"netsniff-ng failed to start. Error output:\n{err}")
                    # No pcap was written; clear so teardown skips upload.
                    self.pcap_file = None
                    self._undo_drop_after_tap()
                    self._restore_promisc()
                    return False
                logger.info(
                    f"netsniff-ng started with PID {self.netsniff_process.pid}."
                )
                return True
            except ConnectionCalledProcessError as e:
                logger.error(f"Failed to start netsniff-ng: {e}")
                self.pcap_file = None
                self._undo_drop_after_tap()
                self._restore_promisc()
                return False

    def capture(self, capture_time=None):
        """
        Starts netsniff-ng, captures packets count set in packets_capture or capture_time in seconds, then stops.
        :param capture_time: Fallback capture time in seconds if self.capture_time is not set (e.g. test_time)
        """
        # Use config capture_time first, fallback to self.capture_time
        effective_capture_time = capture_time if capture_time else self.capture_time
        started = self.start()
        if started:
            if self.packets_capture is None:
                logger.info(
                    f"Capturing traffic for {effective_capture_time} seconds..."
                )
                sleep(effective_capture_time or 0)
                self.stop()
                logger.info("Capture complete.")
            else:
                try:
                    logger.info(
                        f"Capturing traffic for {self.packets_capture} packets..."
                    )
                    # Use effective_capture_time as timeout to allow full test duration for packet capture
                    timeout = (effective_capture_time or 0) + 10

                    if self.netsniff_process.running:
                        self.netsniff_process.wait(timeout=timeout)
                    logger.info("Capture complete.")
                    logger.debug(self.netsniff_process.stdout_text)
                except RemoteProcessTimeoutExpired:
                    logger.warning(
                        "Capture timed out. Probably not enough packets were sent. "
                        "Please adjust packets_capture or capture_time to the test case."
                    )
                    self.stop()
        else:
            logger.error("netsniff-ng did not start; skipping capture.")

    def stop(self):
        """
        Stops all netsniff-ng processes on the host using pkill.
        """
        if not self.netsniff_process:
            logger.debug("No netsniff-ng process to stop.")
            # start() may have raised after changing the netdev.
            self._undo_drop_after_tap()
            self._restore_promisc()
            return

        # Check if process is still running before trying to stop
        if not self.netsniff_process.running:
            logger.debug("netsniff-ng process has already finished.")
            self._reap()
            self._undo_drop_after_tap()
            self._restore_promisc()
            return

        try:
            logger.info("Stopping netsniff-ng...")
            self.netsniff_process.stop(wait=2)
        except SSHRemoteProcessEndException:
            try:
                self.netsniff_process.kill()
            except RemoteProcessInvalidState:
                logger.debug("Process already finished.")
        except RemoteProcessInvalidState:
            logger.debug("Process already finished.")
        else:
            logger.debug("netsniff-ng process stopped gracefully.")
        finally:
            self._reap()
            self._undo_drop_after_tap()
            self._restore_promisc()

    def _reap(self):
        """Make sure no root ``netsniff-ng`` survives the process handle.

        The process handle is a root process: when the SSH user is not root, the handle's kill above fails
        with EPERM. The capture then keeps running as root: it grows the pcap
        while it is being uploaded and holds the interface open for the next
        test. This is the same reason
        ``conftest._reap_ptp_daemons`` reaps ptp4l/phc2sys by argv, and the fix
        is the same -- ``pkill`` on the argv rather than on the handle.

        SIGTERM first, because netsniff-ng flushes and closes the pcap on it;
        SIGKILL only for anything that ignored that, where a truncated pcap is
        still better than a leaked capture.
        """
        connection = self.host.connection
        for signal_name in ("TERM", "KILL"):
            try:
                connection.execute_command(
                    as_root(f"pkill -{signal_name} -x netsniff-ng || true"),
                    expected_return_codes=None,
                )
            except Exception as e:
                logger.debug("pkill -%s netsniff-ng: %s", signal_name, e)
            if signal_name == "TERM":
                sleep(_REAP_GRACE_SEC)

    def _enable_promisc(self, connection):
        """Enable promiscuous mode on the capture interface; remember prior state.

        No-op when the interface has no kernel netdev (e.g. the PF is bound
        to vfio-pci for DPDK use). The caller will still try to start
        netsniff-ng, which will then fail loudly with a useful error.
        """
        try:
            res = connection.execute_command(
                f"ip -o link show dev {self.interface}", expected_return_codes=None
            )
            if res.return_code != 0:
                logger.warning(
                    "No kernel netdev for %s (rc=%s): %s",
                    self.interface,
                    res.return_code,
                    (res.stderr or res.stdout or "").strip(),
                )
                self._promisc_was_off = False
                return
            flags = (res.stdout or "").upper()
            if "PROMISC" in flags:
                # Keeps ownership when an earlier start() is what turned it on.
                return
            set_res = connection.execute_command(
                as_root(f"ip link set dev {self.interface} promisc on"),
                expected_return_codes=None,
            )
            if set_res.return_code != 0:
                logger.warning(
                    "Failed to enable promisc on %s: %s",
                    self.interface,
                    (set_res.stderr or set_res.stdout or "").strip(),
                )
                self._promisc_was_off = False
                return
            self._promisc_was_off = True
            logger.debug("Enabled promiscuous mode on %s", self.interface)
        except Exception as e:
            logger.warning("Could not enable promisc on %s: %s", self.interface, e)
            self._promisc_was_off = False

    def _restore_promisc(self):
        if not self._promisc_was_off:
            return
        try:
            self.host.connection.execute_command(
                as_root(f"ip link set dev {self.interface} promisc off"),
                expected_return_codes=None,
            )
            logger.debug("Restored promiscuous mode off on %s", self.interface)
        except Exception as e:
            logger.warning("Could not restore promisc on %s: %s", self.interface, e)
        finally:
            self._promisc_was_off = False

    def _wait_for_traffic(self, connection):
        """Wait until the stream reaches the capture interface.

        A switch port forwards nothing for up to 30 s after its link comes up, for
        example after the previous test bound the PF to another driver, and it can
        lose packets just after it starts. A capture that waits for its first packet
        records that loss. So take one packet first, and settle when it came late.
        """
        probe_file = os.path.join(self.pcap_dir, "first_packet.pcap")
        started = monotonic()
        # The form of the capture below, so the same grant of root covers it.
        probe = connection.start_process(
            as_root(
                f"netsniff-ng --silent --in {self.interface} --out '{probe_file}' "
                f"-T 0xa1b23c4d --ring-size {_MIN_RING_MIB}MiB --num 1"
                + (f' -f "{self.capture_filter}"' if self.capture_filter else "")
            ),
            stderr_to_stdout=True,
        )
        try:
            if probe.running:
                probe.wait(timeout=TRAFFIC_WAIT_SEC)
        except RemoteProcessTimeoutExpired:
            logger.warning(
                "No packet of the stream on %s in %d s",
                self.interface,
                TRAFFIC_WAIT_SEC,
            )
            self._reap()
        else:
            waited = monotonic() - started
            if waited > 1:
                logger.info(
                    "The stream reached %s after %.1f s; waiting %d s more",
                    self.interface,
                    waited,
                    TRAFFIC_SETTLE_SEC,
                )
                sleep(TRAFFIC_SETTLE_SEC)
        connection.execute_command(
            as_root(f"rm -f '{probe_file}'"), expected_return_codes=None
        )

    def _multicast_dst_ips(self) -> list[str]:
        ips = []
        for m in _DST_IP_RE.finditer(self.capture_filter or ""):
            if 224 <= int(m.group(1)) <= 239:
                ips.append(".".join(m.groups()))
        return ips

    def _drop_after_tap(self, connection):
        """Drop the captured multicast in software right after the capture tap.

        The promiscuous PF hands every packet of the stream to the host IP
        stack, where netfilter (the Docker/k3s rule sets, conntrack) costs so
        much per packet that the RX queue falls behind at ~1 Mpps (UHD 50/60)
        and the NIC drops ~40% of the stream before netsniff-ng sees it. A tc
        ingress rule runs after the packet taps, so the capture still gets
        every packet, while the IP stack gets none of this multicast.
        skip_hw keeps the NIC from dropping it before the tap. This assumes no
        kernel UDP socket on this netdev receives these groups (MTL receives
        them on a VF, or with native AF_XDP before tc): an MTL ``kernel:`` port
        on the capture netdev would lose them. Unicast is left alone.
        """
        ips = self._multicast_dst_ips()
        if not ips:
            return
        dev = self.interface
        self._drop_rules = True  # undo is idempotent, so arm it before any change
        res = connection.execute_command(
            as_root(f"tc qdisc add dev {dev} clsact"), expected_return_codes=None
        )
        self._clsact_added = self._clsact_added or res.return_code == 0
        # Replaces a killed test's or an earlier start()'s rules; flower rejects a
        # duplicate key.
        connection.execute_command(
            as_root(f"tc filter del dev {dev} ingress pref {DROP_AFTER_TAP_PREF}"),
            expected_return_codes=None,
        )
        for ip in ips:
            res = connection.execute_command(
                as_root(
                    f"tc filter add dev {dev} ingress pref {DROP_AFTER_TAP_PREF} "
                    f"protocol ip flower skip_hw dst_ip {ip} action drop"
                ),
                expected_return_codes=None,
            )
            if res.return_code != 0:
                logger.warning(
                    "Could not drop %s after the capture tap on %s: %s",
                    ip,
                    dev,
                    (res.stderr or res.stdout or "").strip(),
                )
        logger.debug("Dropping %s after the capture tap on %s", ips, dev)

    def _undo_drop_after_tap(self):
        if not self._drop_rules:
            return
        dev = self.interface
        connection = self.host.connection
        try:
            res = connection.execute_command(
                as_root(f"tc filter del dev {dev} ingress pref {DROP_AFTER_TAP_PREF}"),
                expected_return_codes=None,
            )
            if res.return_code != 0:
                logger.warning(
                    "Could not remove the capture drop on %s, the multicast stays "
                    "dropped for the host: %s",
                    dev,
                    (res.stderr or res.stdout or "").strip(),
                )
            # Remove the qdisc only if it is ours and nobody added filters to it.
            if self._clsact_added:
                res = connection.execute_command(
                    f"tc filter show dev {dev} ingress; tc filter show dev {dev} egress",
                    shell=True,
                    expected_return_codes=None,
                )
                if not (res.stdout or "").strip():
                    connection.execute_command(
                        as_root(f"tc qdisc del dev {dev} clsact"),
                        expected_return_codes=None,
                    )
        except Exception as e:
            logger.warning("Could not remove the capture drop on %s: %s", dev, e)
        finally:
            self._drop_rules = False
            self._clsact_added = False

    def update_filter(self, src_ip=None, dst_ip=None):
        """
        Updates the capture filter with new source and/or destination IP addresses.
        :param src_ip: New source IP address to filter (optional).
        :param dst_ip: Destination IP to filter, or several (an ST 2022-7
            session's two copies go into one pcap so EBU judges both).
        """
        filters = []
        if src_ip:
            filters.append(f"src {src_ip}")
        if dst_ip:
            dst_ips = [dst_ip] if isinstance(dst_ip, str) else list(dst_ip)
            clause = " or ".join(f"dst {ip}" for ip in dst_ips)
            filters.append(f"({clause})" if len(dst_ips) > 1 else clause)
        if len(filters) > 1:
            self.capture_filter = " and ".join(filters)
        elif len(filters) == 1:
            self.capture_filter = filters[0]
        logger.info(f"Updated capture filter to: {self.capture_filter}")
