# SPDX-License-Identifier: BSD-3-Clause
# Copyright(c) 2026 Intel Corporation
"""Base application class providing unified interface for media framework adapters."""

import logging
import re
import signal
import time
from abc import ABC, abstractmethod
from dataclasses import dataclass, field
from typing import Callable, Optional, Sequence

from .config.universal_params import UNIVERSAL_PARAMS
from .const import KAHAWAI_CFG
from .execute import kill_stale_processes, log_fail, run
from .integrity import min_expected_frames
from .integrity_session import NO_INTEGRITY, IntegrityIntent
from .pcap_compliance import CAPTURE_SETTLE_TIME, NO_COMPLIANCE, CaptureIntent

# Seconds a wall-clock run waits for a bounded spec after it stops the others.
BOUNDED_WALL_CLOCK_WAIT_S = 60
# Seconds of a fast metadata capture: the capture of a case (ST 2110-41 §7
# averages Rnominal over 10 s, and the stream starts a little after the
# capture), the shortest one, and its end before the run.
FMD_CAPTURE_TIME = 13
FMD_MIN_CAPTURE_TIME = 10
FMD_CAPTURE_MARGIN = 5

logger = logging.getLogger(__name__)


# Maximum time (seconds) MTL's mt_ptp_wait_stable() may block before
# --test_time starts counting.  Shell timeout and Python wait must account
# for this worst-case delay when PTP is enabled.
MTL_PTP_INTERNAL_TIMEOUT = 180


# ST22P codec -> name prefix of the plugin device its sessions must get, as
# st_plugin.c logs it ("get one session at <n> on dev <name>"). Any other
# device, the sample plugin for one, means the codec under test did not run.
_KAHAWAI_ENV_PREFIX = "env KAHAWAI_CFG_PATH="
ST22_CODEC_DEVICES = {
    "JPEG-XS": "st22_svt_jpeg_xs_plugin",
    "H264_CBR": "st22_plugin_avcodec",
}
_ST22_SESSION_DEV_RE = re.compile(
    r"st22_get_(encoder|decoder)_session\(\d+\), get one session at \d+ on dev ([^\s,]+)"
)
_PACING_LOG_NAMES = {
    "auto": "auto",
    "rl": "ratelimit",
    "tsc": "tsc",
    "tsn": "tsn",
    "ptp": "ptp",
    "be": "be",
    "tsc_narrow": "tsc_narrow",
}
# The name ends at a comma: tv_attach logs "pacing way: tsc, bulk 16".
_SESSION_PACING_RE = re.compile(r"tv_attach\((\d+)\),.*?pacing way:\s*([^,\s]+)")
_PACING_DOWNGRADE_MARKERS = (
    "fallback to tsc as rl fail",
    "fallback to tsc as rl init fail",
    "use tsc as shared tx queue",
    "different pacing detected, all set to tsc",
)
_SRSS_INIT_RE = re.compile(r"mt_srss_init\((\d+)\), succ with shared rss mode")
_SRSS_RX_RE = re.compile(r"srss_stat\((\d+),(\d+)\), pkts rx (\d+)")
_SRSS_STREAM_FLOOR = 10_000
_PORT_TYPE_NAMES = {
    0: "err",
    1: "vf",
    2: "pf",
    3: "dpdk_af_xdp",
    4: "dpdk_af_pkt",
    5: "kernel_socket",
    6: "native_af_xdp",
}
_PORT_TYPE_RE = re.compile(r"mt_dev_if_init\((\d+)\), port_id \d+ port_type (\d+)")
# libmtl's RX video per-port stat line, printed only for a two-port (ST 2022-7) session.
_RX_PORT_ARRIVALS_RE = re.compile(
    r"RX_VIDEO_SESSION\(\d+,\d+\): per-port arrivals "
    r"P=(\d+) pkts \([^)]*\), R=(\d+) pkts"
)
_VIRTIO_RE = re.compile(
    r"dev_if_init_virtio_user\((\d+)\), succ, kernel interface (\S+)"
)
_AF_XDP_COPY_MARKERS = (
    "user special to copy mode only",
    "xsk create with zero copy fail",
)
# any libmtl TX video stat line: tells whether the stat dump was printed at all
_TX_VIDEO_STAT_RE = re.compile(r"TX_VIDEO_SESSION\(\d+,\d+\):")
# libmtl's per-period rise of stat_error_user_timestamp, printed only when it rose
_TX_USER_TIMESTAMP_ERR_RE = re.compile(
    r"TX_VIDEO_SESSION\(\d+,\d+\): error user timestamp (\d+)"
)
# libmtl's RX timing parser: first packet time of a frame after its epoch.
_RX_TIMING_FPT_RE = re.compile(r"rv_tp_stat\((\d+)\),\s*FPT AVG (-?[\d.]+)")
_RX_TIMING_RE = re.compile(
    r"rv_tp_stat\((\d+),(\d+)\),\s*COMPLIANT NARROW (\d+) WIDE (\d+) FAILED (\d+)"
)


def st22_codec_devices_ok(output: str, codec: str, sides: Sequence[str]) -> bool:
    """Return True when each *side* ("encoder", "decoder") has st22 sessions in
    *output* and all of them run on the plugin of *codec*."""
    prefix = ST22_CODEC_DEVICES.get(codec)
    if prefix is None:
        return True
    devices = {side: [] for side in sides}
    for side, device in _ST22_SESSION_DEV_RE.findall(output or ""):
        if side in devices:
            devices[side].append(device)
    for side, found in devices.items():
        if not found or not all(device.startswith(prefix) for device in found):
            logger.error(
                f"ST22P {codec}: {side} sessions got {found or 'no device'}, expected {prefix}*"
            )
            return False
    return True


@dataclass
class ProcSpec:
    """Specification for one process inside a :meth:`Application._run_proc_group` call.

    Attributes:
        cmd: Shell command to run (already wrapped with ``timeout`` if
            ``bounded`` is True; ``_run_proc_group`` does NOT wrap).
        host: Target host connection.
        label: Human-readable name used in log lines and as a stdout key.
        bounded: True if the command self-terminates (e.g. wrapped in
            ``timeout N`` or has its own ``--test_time``). False for
            indefinitely-running streams that the orchestrator must stop.
        captured_output: Filled in by :meth:`Application._run_proc_group`
            after stdout has been read.
        proc: Filled in by :meth:`Application._run_proc_group` with the
            live process handle (mfd-connect ``Process``).
    """

    cmd: str
    host: object
    label: str
    bounded: bool = True
    captured_output: str = ""
    proc: object = field(default=None, repr=False)


class Application(ABC):
    """Abstract base class shared by all framework adapters (RxTxApp / FFmpeg / GStreamer).

    Unified model:
      1. create_command(...) MUST be called first. It populates:
         - self.command: full shell command string ready to run
         - self.config: optional dict (RxTxApp) written immediately if a config_file_path is supplied
      2. execute_test(...) ONLY executes already prepared command(s); it NEVER builds commands.
         - Single-host: call execute_test with host=...
         - Dual-host: create TWO application objects (tx_app, rx_app) each with its own create_command();
           then call tx_app.execute_test(tx_host=..., rx_host=..., rx_app=rx_app).
      3. validate_results() now has a uniform no-argument signature and consumes internal state
         (self.params, self.config, self.last_output, and any produced files).
    """

    def __init__(self, app_path, config_file_path=None):
        self.app_path = app_path
        self.config_file_path = config_file_path
        self.params = UNIVERSAL_PARAMS.copy()
        self._user_provided_params = set()
        # host.dma_device (set by nic_port_list's Nicctl.bind_dma()), stashed
        # by app_factory -- see conftest.py for where that value comes from.
        # When it is set, create_command() turns on dma_auto, unless the
        # caller passed dma_dev= itself: the library then probes the DMA
        # devices on the NUMA node of the ports.
        self._default_dma_dev: str | None = None
        self.command: str | None = None
        self.config: dict | None = None
        self.last_output: str | None = None
        self.last_return_code: int | None = None
        # Process lifecycle tracking (set by start_process / stop_process)
        self._process = None
        self._host = None
        # Per-test output artifacts on the remote host. Subclasses populate
        # this in ``prepare_execution``; the base class deletes the files
        # after ``validate_results`` unless ``params['keep_output']`` is True.
        self._output_files: list[str] = []

    @property
    def output_files(self) -> list[str]:
        """Per-test output artifacts produced by the most recent run.

        Tests that pass ``keep_output=True`` can read the path(s) here to
        feed a follow-up integrity check before cleanup.
        """
        return list(self._output_files)

    @abstractmethod
    def get_app_name(self) -> str:
        """Return the application name (e.g., 'RxTxApp', 'FFmpeg', 'GStreamer')."""
        pass

    @abstractmethod
    def get_executable_name(self) -> str:
        """Return the executable name for this framework."""
        pass

    def create_command(self, **kwargs):
        """Populate self.command (and optionally self.config) from user parameters.

        This method handles common setup, then delegates to the framework-specific
        _create_command_and_config() abstract method.

        st20p universal parameter contract: every adapter's ``session_type=
        "st20p"`` path must honor ``width``, ``height``, ``framerate``,
        ``pixel_format``, ``transport_format``, ``input_file``, ``output_file``,
        ``packing``, ``test_mode``, ``test_time`` and ``keep_output`` with the
        same meaning. This is what lets a test sweep formats with one
        ``create_command(...)`` call shared across every app, instead of a
        per-app translation layer in the test body.

        Args:
            **kwargs: Universal parameters to set before building command

        Returns:
            Tuple of (command_string, config_dict_or_None) for backward compatibility
        """
        # Reset params to defaults on every invocation. The application instances
        # (e.g. the ``rxtxapp`` fixture) are session-scoped and reused across
        # tests; without this reset, parameters set by an earlier test
        # (rx_timing_parser, tx_no_chain, replicas, enable_ptp, framerate, …)
        # silently leak into the next test and cause spurious failures.
        self.params = UNIVERSAL_PARAMS.copy()
        self.set_params(**kwargs)
        # A TX-only process does not probe: it would take the devices of the RX.
        if (
            "dma_dev" not in self._user_provided_params
            and self._default_dma_dev
            and self.params.get("direction") != "tx"
        ):
            self.params["dma_auto"] = True
        self.command, self.config = self._create_command_and_config()
        return self.command, self.config

    @abstractmethod
    def _create_command_and_config(self) -> tuple:
        """Framework-specific command and config generation.

        Subclasses must implement this to build their specific command line
        and configuration from self.params.

        Returns:
            Tuple of (command_string, config_dict_or_None)
        """
        raise NotImplementedError

    @abstractmethod
    def validate_results(self, fail_on_error: bool = True) -> bool:  # type: ignore[override]
        """Framework-specific validation implemented by subclasses.

        Subclasses should read: self.params, self.config, self.last_output, etc.
        Must return True/False. When ``fail_on_error`` is False, subclasses
        should suppress side effects such as ``log_fail`` and simply return
        False / raise AssertionError so the caller can decide.
        """
        raise NotImplementedError

    def _fail_validation(self, msg: str, fail_on_error: bool) -> None:
        """Uniform soft/hard failure path for ``validate_results`` subclasses.

        - ``fail_on_error=True``: record a pytest failure via ``log_fail`` and
          raise ``AssertionError`` so the test stops.
        - ``fail_on_error=False``: log at INFO and raise ``AssertionError``
          without recording a pytest failure. Callers (e.g. performance
          binary-search loops) catch the exception and treat it as a soft
          ``False`` without aborting the run.

        Always raises; never returns.
        """
        if fail_on_error:
            log_fail(msg)
        else:
            logger.info("validate_results soft-fail (fail_on_error=False): %s", msg)
        raise AssertionError(msg)

    def _resolve_capture_dst_ips(self) -> tuple[str, ...]:
        """Return the destination IPs netsniff should filter on, or empty.

        Subclasses override this when their config schema exposes the TX
        destination(s). The default returns an empty tuple, which makes
        :meth:`ComplianceSession.arm() <mtl_engine.pcap_compliance.ComplianceSession.arm>`
        skip the capture with a warning rather than raising.
        """
        return ()

    def capture_intent(self) -> CaptureIntent:
        """Build the :class:`CaptureIntent` a compliance session needs to arm/evaluate.

        The only seam between an Application and ``pcap_compliance``: this
        method is the sole place adapter/session state crosses the boundary,
        so neither side reaches into the other's internals.
        """
        ptp_wait = (
            self.params.get("ptp_sync_time", 50)
            if self.params.get("enable_ptp", False)
            else 0
        )
        # Only an st30p session's params describe its audio: every other session
        # still carries the UNIVERSAL_PARAMS audio defaults.
        audio = self.params if self.params.get("session_type") == "st30p" else {}
        settle_time = self.params.get("capture_settle_time", CAPTURE_SETTLE_TIME)
        capture_time = self.params.get("test_time", 30)
        fast_metadata_streams = self._fast_metadata_streams()
        if fast_metadata_streams:
            # K1 counts the tail gap to the stop of the capture, so the capture
            # ends while TX still sends, before the run ends, but holds the
            # 10 s that the packet rate of ST 2110-41 §7 needs.
            capture_time = max(
                FMD_MIN_CAPTURE_TIME,
                capture_time - settle_time - self._fmd_capture_margin(),
            )
        return CaptureIntent(
            dst_ips=self._resolve_capture_dst_ips(),
            capture_time=capture_time,
            settle_time=settle_time,
            ptp_wait=ptp_wait,
            packing=self.params.get("packing"),
            pacing=self.params.get("pacing"),
            width=self.params.get("width"),
            height=self.params.get("height"),
            framerate=self.params.get("framerate"),
            expected_video_streams=self._expected_video_streams(),
            audio_format=audio.get("audio_format"),
            audio_channels=audio.get("audio_channels"),
            audio_sampling=audio.get("audio_sampling"),
            audio_ptime=audio.get("audio_ptime"),
            fast_metadata_streams=fast_metadata_streams,
        )

    def _fmd_capture_margin(self) -> int:
        """Seconds from the end of a fast metadata capture to the end of the run."""
        return FMD_CAPTURE_MARGIN

    def fmd_test_time(
        self,
        test_time: int,
        compliance=NO_COMPLIANCE,
        settle_time: int = CAPTURE_SETTLE_TIME,
    ) -> int:
        """The test_time of a fast metadata run: with a capture, *settle_time*
        (the capture_settle_time of the run), FMD_CAPTURE_TIME and the margin."""
        if not compliance.enabled:
            return test_time
        margin = self._fmd_capture_margin()
        return max(test_time, settle_time + FMD_CAPTURE_TIME + margin)

    def create_fast_metadata_command(
        self, test_time: int, compliance=NO_COMPLIANCE, **params
    ) -> int:
        """create_command() of one st40p fast metadata session, multicast at
        p59 with payload type 115 unless *params* set them. Returns the
        test_time of the run: give it to execute_test()."""
        settle_time = params.get("capture_settle_time", CAPTURE_SETTLE_TIME)
        test_time = self.fmd_test_time(test_time, compliance, settle_time)
        params.setdefault("test_mode", "multicast")
        params.setdefault("framerate", "p59")
        params.setdefault("payload_type", 115)
        self.create_command(
            session_type="st40p", fast_metadata=True, test_time=test_time, **params
        )
        return test_time

    def _refuse_sparse_fast_metadata(self) -> None:
        """Only RxTxApp sends sparse fast metadata and fast metadata keep-alives."""
        p = self.params
        if p.get("fastmetadata_frame_every", 1) != 1 or p.get(
            "fastmetadata_keep_alive"
        ):
            raise ValueError(
                "fastmetadata_frame_every and fastmetadata_keep_alive are RxTxApp only"
            )

    def _fast_metadata_streams(self) -> tuple[str, ...]:
        """ "IP:PORT" of each ST 2110-41 stream that the run sends."""
        if self.params.get("session_type") != "st40p" or not self.params.get(
            "fast_metadata"
        ):
            return ()
        port = self.params["port"]
        return tuple(f"{ip}:{port}" for ip in self._resolve_capture_dst_ips())

    def _expected_video_streams(self) -> int:
        """Return the number of configured ST20 video streams."""
        sessions = self.params.get("sessions") or []
        if sessions:
            return sum(
                int(session.get("replicas", 1))
                for session in sessions
                if session.get("session_type") == "st20p"
            )
        if self.params.get("session_type") == "st20p":
            return int(self.params.get("replicas", 1))
        return 0

    def rx_recording_cap(self) -> int:
        """Bytes at which this app stops writing an RX recording, 0 if unbounded.

        ``rx_max_file_size`` is a universal parameter, but only the adapters that
        actually hand it to a receiver that enforces it override this.
        """
        return 0

    def integrity_intent(self, test_repo_path: str, host) -> IntegrityIntent:
        """Build the :class:`IntegrityIntent` an ``IntegritySession`` needs to evaluate.

        Mirrors :meth:`capture_intent` -- the sole seam between an
        Application and ``mtl_engine.integrity_session``. Reads
        ``input_file``/``output_file`` directly from ``self.params`` rather
        than ``self._output_files`` so it works identically for every
        adapter, including RxTxApp, which never populates
        ``self._output_files`` (it has no auto-cleanup to avoid). Populates
        both the video and audio field groups unconditionally -- cheap, and
        ``IntegritySession`` only reads the group ``kind`` selects.
        """
        kind = "audio" if self.params.get("session_type") == "st30p" else "video"
        return IntegrityIntent(
            host=host,
            test_repo_path=test_repo_path,
            src_url=self.params.get("input_file"),
            out_url=self.params.get("output_file"),
            kind=kind,
            width=self.params.get("width"),
            height=self.params.get("height"),
            file_format=self.params.get("pixel_format"),
            min_frames=min_expected_frames(
                self.extract_framerate(self.params.get("framerate")),
                self.params.get("test_time") or 30,
            ),
            max_file_size=self.rx_recording_cap(),
            audio_format=self.params.get("audio_format"),
            audio_channels=self.params.get("audio_channels"),
            audio_sampling=self.params.get("audio_sampling"),
            audio_ptime=self.params.get("audio_ptime"),
            test_time=self.params.get("test_time") or 30,
        )

    def integrity_intents(self, test_repo_path: str, host) -> list[IntegrityIntent]:
        """One intent per RX recording to verify; adapters that run one stream
        have exactly one."""
        return [self.integrity_intent(test_repo_path, host)]

    def set_params(self, **kwargs):
        """Set parameters from user input and track which were provided."""
        self._user_provided_params = set(kwargs.keys())

        for param, value in kwargs.items():
            if param in self.params:
                self.params[param] = value
            else:
                raise ValueError(f"Unknown parameter: {param}")

    def get_executable_path(self) -> str:
        """Get the full path to the executable based on framework type.

        ``app_path`` must be a directory-only path.  ``get_executable_name()``
        must return the bare executable name.  A ``ValueError`` is raised when
        ``app_path`` already contains the executable name — callers should fix
        the constant / variable they pass as ``app_path``.
        """
        executable_name = self.get_executable_name()

        # For applications with specific paths, combine with directory
        if self.app_path and not executable_name.startswith("/"):
            if self.app_path.endswith(f"/{executable_name}"):
                raise ValueError(
                    f"app_path must be a directory, not a full executable path. "
                    f"Got '{self.app_path}' which already ends with "
                    f"'/{executable_name}'. Pass the directory only."
                )
            if self.app_path.endswith("/"):
                return f"{self.app_path}{executable_name}"
            return f"{self.app_path}/{executable_name}"
        else:
            # For system executables or full paths
            return executable_name

    def was_user_provided(self, param_name: str) -> bool:
        """Check if a parameter was explicitly provided by the user."""
        return param_name in self._user_provided_params

    def count_tx_dropped_frames(self) -> int:
        """Total TX frames the MTL pipeline dropped during the last run.

        MTL logs, at every stats interval, a TX pipeline line such as
        ``TX_st20p(0), frame get try X succ Y, put Z, drop D`` (st20p/st22p/
        st30p/st40p share the shape). Each interval resets its own counter, so
        the run total is the sum of the per-interval ``drop`` values. This
        output is emitted by the library itself, independent of which framework
        drives it, so the parsing belongs here in the base class rather than in
        any single adapter.

        Returns the summed drop count, or -1 if no TX pipeline stats line was
        found in the captured output.
        """
        if not self.last_output:
            return -1
        pattern = re.compile(
            r"TX_st\d\dp\(\d+\),\s*frame get try \d+ succ \d+, put \d+, drop (\d+)"
        )
        total = 0
        seen = False
        for line in self.last_output.split("\n"):
            m = pattern.search(line)
            if m:
                seen = True
                total += int(m.group(1))
        return total if seen else -1

    def count_tx_user_timestamp_errors(self) -> int:
        """TX video ``stat_error_user_timestamp`` total of the last run.

        libmtl prints ``TX_VIDEO_SESSION(m,s): error user timestamp N`` with
        the rise N of one stat period, and only when it rose, so the run total
        is the sum and no line means 0. The stat dump is notice level, so a
        run that printed no ``TX_VIDEO_SESSION`` stat line at all (``log_level``
        warning or above) returns -1: it cannot tell.
        """
        output = self.last_output or ""
        if not _TX_VIDEO_STAT_RE.search(output):
            return -1
        return sum(int(m.group(1)) for m in _TX_USER_TIMESTAMP_ERR_RE.finditer(output))

    def rx_first_packet_times_ns(self) -> list[float]:
        """Per stat period FPT averages of the MTL RX timing parser, in ns.

        FPT is the time from a frame's epoch to its first packet at RX, as
        ``rv_tp_stat(s), FPT AVG x`` reports it. A period with no frame
        reports -1. Session indices are dropped, so several RX sessions
        interleave. The FPT lines are info level: they need
        ``rx_timing_parser`` and ``log_level`` info or lower.
        """
        return [
            float(m.group(2))
            for m in _RX_TIMING_FPT_RE.finditer(self.last_output or "")
        ]

    def tx_user_pacing_applied(self) -> bool:
        """Whether the app put the TX user pacing flags on its session.

        Each adapter that supports ``user_pacing`` says how it reports this;
        the library does not log the flags.
        """
        raise NotImplementedError(
            f"{type(self).__name__} cannot report whether user pacing was applied"
        )

    def _session_pacing_ways(self) -> list[str]:
        """Return final per-session pacing ways in attach order."""
        return [
            match.group(2)
            for match in _SESSION_PACING_RE.finditer(self.last_output or "")
        ]

    def assert_pacing_way(self, expected: str, *, allow_downgrade: bool = False):
        """Assert every TX video session resolved to ``expected``."""
        if expected not in _PACING_LOG_NAMES:
            raise ValueError(f"unknown pacing_way {expected!r}")

        ways = self._session_pacing_ways()
        assert ways, (
            "no 'tv_attach(...) pacing way:' line in application output; "
            "the session did not attach or info logging is disabled"
        )
        if expected == "auto":
            return ways

        want = _PACING_LOG_NAMES[expected]
        wrong = [way for way in ways if way != want]
        downgrades = [
            marker
            for marker in _PACING_DOWNGRADE_MARKERS
            if marker in (self.last_output or "")
        ]
        assert not wrong, (
            f"requested pacing_way={expected!r} but session(s) resolved to "
            f"{wrong}; downgrade markers: {downgrades or 'none'}"
        )
        if expected in ("rl", "tsn") and not allow_downgrade:
            assert not downgrades, (
                f"pacing_way={expected!r} resolved at attach but MTL reported "
                f"a downgrade: {downgrades}"
            )
        return ways

    def assert_rss_mode(self, expected: str):
        """Assert the RX dispatch path matches ``expected``."""
        if expected not in ("none", "l3", "l3_l4"):
            raise ValueError(f"unknown rss_mode {expected!r}")

        ports = [
            int(match.group(1))
            for match in _SRSS_INIT_RE.finditer(self.last_output or "")
        ]
        totals: dict[int, int] = {}
        for match in _SRSS_RX_RE.finditer(self.last_output or ""):
            port = int(match.group(1))
            totals[port] = totals.get(port, 0) + int(match.group(3))

        if expected == "none":
            assert not ports, (
                f"rss_mode='none' used shared RSS on port(s) {ports} " f"(rx {totals})"
            )
            return totals

        assert (
            ports
        ), f"rss_mode={expected!r} requested but shared RSS did not initialize"
        assert max(totals.values(), default=0) >= _SRSS_STREAM_FLOOR, (
            f"rss_mode={expected!r} initialized shared RSS on {ports}, but the "
            f"stream did not traverse it (rx {totals})"
        )
        return totals

    def assert_port_types(self, expected: list[str | None]):
        """Assert each port resolved to the requested backend."""
        resolved = {
            int(match.group(1)): _PORT_TYPE_NAMES.get(
                int(match.group(2)), f"unknown({match.group(2)})"
            )
            for match in _PORT_TYPE_RE.finditer(self.last_output or "")
        }
        assert resolved, "no resolved port types found in application output"
        for port, want in enumerate(expected):
            if want is None:
                continue
            assert resolved.get(port) == want, (
                f"requested {want!r} on port {port}, but MTL resolved "
                f"{resolved.get(port)!r} (all ports: {resolved})"
            )
        return resolved

    def assert_redundant_paths(self) -> None:
        """Assert the ST 2022-7 receiver got the stream on both legs.

        Either leg alone completes every frame, so a delivered stream does not
        show that the redundant leg carried anything. Each leg carries a full
        copy, so each must bring at least half as many packets as the other,
        which leaves room for a transient loss on one leg.
        """
        arrivals = [
            (int(p), int(r))
            for p, r in _RX_PORT_ARRIVALS_RE.findall(self.last_output or "")
        ]
        assert arrivals, "no per-port arrival counts found in application output"
        primary = sum(p for p, _ in arrivals)
        redundant = sum(r for _, r in arrivals)
        assert (
            2 * min(primary, redundant) >= max(primary, redundant) > 0
        ), f"ST 2022-7 receiver got {primary} packets on P and {redundant} on R"

    def assert_virtio_user(self, ports: list[int]):
        """Assert virtio-user initialized on each requested port."""
        initialized = [
            int(match.group(1)) for match in _VIRTIO_RE.finditer(self.last_output or "")
        ]
        missing = [port for port in ports if port not in initialized]
        assert not missing, (
            f"virtio-user did not initialize on port(s) {missing}; "
            f"initialized on {initialized or 'none'}"
        )
        return initialized

    def assert_af_xdp_zero_copy(self, expected: bool) -> None:
        """Assert whether native AF_XDP used zero-copy mode."""
        output = self.last_output or ""
        markers = [marker for marker in _AF_XDP_COPY_MARKERS if marker in output]
        if expected:
            assert not markers, f"AF_XDP fell back to copy mode: {markers}"
        else:
            assert (
                _AF_XDP_COPY_MARKERS[0] in output
            ), "AF_XDP copy mode was requested but its marker was absent"

    def assert_tsn_unsupported(self) -> None:
        """Assert TSN failed because the port lacks launch-time support."""
        assert self.last_return_code not in (
            0,
            None,
        ), "TSN initialization unexpectedly succeeded"
        marker = "this port not support tsn launch time"
        assert marker in (self.last_output or ""), (
            "TSN failed without the unsupported-launch-time error; return code "
            f"was {self.last_return_code}"
        )

    def assert_rejected(self, marker: str) -> None:
        """Assert the run failed, and failed with MTL's ``marker`` error.

        For cases that feed MTL a setting it must refuse. The marker keeps an
        unrelated failure, e.g. a port that never came up, from passing.
        """
        assert self.last_return_code not in (
            0,
            None,
        ), f"MTL accepted a setting it should reject with '{marker}'"
        assert marker in (self.last_output or ""), (
            f"run failed without the '{marker}' error; return code was "
            f"{self.last_return_code}"
        )

    def assert_rx_timing_compliance(
        self, expected_sessions: int = 1, require_narrow: bool = True
    ) -> dict[tuple[int, int], dict[str, int]]:
        """Assert every expected ST20 RX session reported RX timing results.

        With ``require_narrow`` (the default), every reported interval must
        also be narrow compliant.
        """
        totals: dict[tuple[int, int], dict[str, int]] = {}
        for match in _RX_TIMING_RE.finditer(self.last_output or ""):
            key = (int(match.group(1)), int(match.group(2)))
            counts = totals.setdefault(key, {"narrow": 0, "wide": 0, "failed": 0})
            counts["narrow"] += int(match.group(3))
            counts["wide"] += int(match.group(4))
            counts["failed"] += int(match.group(5))

        assert totals, (
            "rx_timing_parser was enabled but no rv_tp_stat compliance results "
            "were found in application output"
        )
        assert len(totals) == expected_sessions, (
            f"rx_timing_parser reported {len(totals)} video session(s), but "
            f"{expected_sessions} were expected: {totals}"
        )
        if not require_narrow:
            return totals
        non_narrow = {
            session: counts
            for session, counts in totals.items()
            if counts["narrow"] == 0 or counts["wide"] or counts["failed"]
        }
        assert not non_narrow, (
            "MTL RX timing parser did not report narrow compliance for every "
            f"video session: {non_narrow}"
        )
        return totals

    def prepare_execution(self, build: str, host=None, **kwargs):
        """Hook method called before execution to perform framework-specific setup.

        Subclasses can override this to write config files, set up environment, etc.
        Default implementation does nothing.

        Args:
            build: Build directory path
            host: Host connection object
            **kwargs: Additional arguments passed from execute_test
        """
        pass

    def with_local_kahawai(self, command: str, build: str) -> str:
        """Return *command* with ``KAHAWAI_CFG_PATH`` set to the plugin registry
        of the local install in *build*.

        RxTxApp and FFmpeg run with ``cwd=build``. Without ``KAHAWAI_CFG_PATH``
        libmtl reads the tracked ``kahawai.json``, which disables JPEG XS and
        enables the sample plugin in /usr/local. Returns *command* unchanged
        when it already sets ``KAHAWAI_CFG_PATH``.
        """
        if command.startswith(_KAHAWAI_ENV_PREFIX):
            return command
        return f"{_KAHAWAI_ENV_PREFIX}{build}/{KAHAWAI_CFG} {command}"

    def execute_test(
        self,
        build: str,
        test_time: int = 30,
        host=None,
        tx_host=None,
        rx_host=None,
        rx_app=None,
        sleep_interval: int = 4,
        tx_first: bool = True,
        compliance=NO_COMPLIANCE,
        integrity=NO_INTEGRITY,
        interface_setup=None,
        fail_on_error: bool = True,
    ) -> bool:
        """Execute a prepared command (or two for dual host).

        Usage patterns:
          # Single host
          app.create_command(...)
          app.execute_test(build=..., host=my_host, test_time=10)

          # Dual host
          tx_app.create_command(direction='tx', ...)
          rx_app.create_command(direction='rx', ...)
          tx_app.execute_test(build=..., tx_host=hostA, rx_host=hostB, rx_app=rx_app)

        Args:
            interface_setup: Optional InterfaceSetup helper. Forwarded to framework
                ``prepare_execution`` so frameworks (e.g. RxTxApp) can configure
                kernel-socket interfaces and register IPs for cleanup.
            fail_on_error: When True (default) propagate validation failures
                (AssertionError) to the caller. When False, swallow validation
                failures and return ``False`` instead. Used by performance/binary
                search tests that drive the call site based on the boolean.
        """
        is_dual = tx_host is not None and rx_host is not None
        if is_dual and not rx_app:
            raise ValueError("rx_app instance required for dual-host execution")
        if not is_dual and not host:
            raise ValueError("host required for single-host execution")
        if is_dual and compliance is not NO_COMPLIANCE:
            raise ValueError(
                "compliance capture is single-host only -- dual-host "
                "execute_test() never arms or evaluates it. Pass "
                "compliance=NO_COMPLIANCE (the default) for dual-host tests."
            )
        if is_dual and integrity is not NO_INTEGRITY:
            raise ValueError(
                "integrity checking via execute_test() is single-host only -- "
                "dual-host execute_test() never evaluates it. Pass "
                "integrity=NO_INTEGRITY (the default) for dual-host tests."
            )

        if not self.command:
            raise RuntimeError("create_command() must be called before execute_test()")
        framework_name = self.get_app_name()

        # Framework-specific preparation
        if not is_dual:
            self.prepare_execution(
                build=build, host=host, interface_setup=interface_setup
            )
        else:
            self.prepare_execution(
                build=build, host=tx_host, interface_setup=interface_setup
            )
            rx_app.prepare_execution(
                build=build, host=rx_host, interface_setup=interface_setup
            )

        effective_test_time, ptp_timeout_budget = self._apply_ptp_extension(test_time)
        wait_timeout = (effective_test_time or 0) + self.params.get(
            "process_timeout_buffer", 90
        )
        wait_timeout += ptp_timeout_budget
        cmd_test_time = effective_test_time + ptp_timeout_budget

        # Fired once after the primary process starts (single-host only) so
        # the helper stays oblivious to capture; arm() is a no-op when
        # ``compliance`` is ``NO_COMPLIANCE``. Built once and reused for
        # evaluate() below so both see the exact same snapshot of self.params
        # (self.params is mutable and must not be re-read mid-run).
        intent = self.capture_intent()
        integrity_intents = self.integrity_intents(build, host)

        if not is_dual:
            specs = [
                ProcSpec(
                    cmd=self.add_timeout(self.command, cmd_test_time),
                    host=host,
                    label=framework_name,
                    bounded=True,
                )
            ]
            self._run_proc_group(
                specs,
                build=build,
                test_time=effective_test_time,
                proc_wait_timeout=wait_timeout,
                after_first_start=lambda _proc: compliance.arm(intent),
            )
            self.last_output = specs[0].captured_output
            self.last_return_code = self._safe_return_code(specs[0].proc)
            return self._finalize_run(
                compliance,
                intent,
                fail_on_error,
                integrity=integrity,
                integrity_intents=integrity_intents,
            )

        # Dual-host: 2 bounded procs across 2 hosts.
        if not rx_app.command:
            raise RuntimeError(
                "rx_app has no prepared command (call create_command first)"
            )
        tx_spec = ProcSpec(
            cmd=self.add_timeout(self.command, cmd_test_time),
            host=tx_host,
            label=f"{framework_name}-TX",
            bounded=True,
        )
        rx_spec = ProcSpec(
            cmd=rx_app.add_timeout(rx_app.command, cmd_test_time),
            host=rx_host,
            label=f"{rx_app.get_app_name()}-RX",
            bounded=True,
        )
        ordered = [tx_spec, rx_spec] if tx_first else [rx_spec, tx_spec]
        self._run_proc_group(
            specs=ordered,
            build=build,
            test_time=effective_test_time,
            proc_wait_timeout=wait_timeout,
            sleep_interval=sleep_interval,
        )
        self.last_output = tx_spec.captured_output
        self.last_return_code = self._safe_return_code(tx_spec.proc)
        rx_app.last_output = rx_spec.captured_output
        rx_app.last_return_code = self._safe_return_code(rx_spec.proc)
        try:
            tx_ok = self.validate_results()
            rx_ok = rx_app.validate_results()
        except AssertionError:
            if fail_on_error:
                raise
            logger.info(
                f"{framework_name} validation failed (fail_on_error=False); returning False"
            )
            return False
        return tx_ok and rx_ok

    # ------------------------------------------------- shared orchestration
    def _apply_ptp_extension(self, test_time: int) -> tuple[int, int]:
        """Extend ``test_time`` and ``self.command`` for PTP sync overhead.

        Returns ``(effective_test_time, ptp_timeout_budget)``. When PTP is
        disabled both pass-through; when enabled, ``test_time`` is bumped by
        ``ptp_sync_time`` and the in-process ``--test_time N`` (if any) is
        rewritten so the application's data window survives PTP startup
        (otherwise the wrapper kills it with rc=124 mid-sync).
        """
        if not self.params.get("enable_ptp", False):
            return test_time, 0
        ptp_sync_time = self.params.get("ptp_sync_time", 50)
        effective = test_time + ptp_sync_time
        logger.info(
            "PTP enabled: added %ds for sync (total: %ds)", ptp_sync_time, effective
        )
        new_cmd, n_subs = re.subn(
            r"(--test_time\s+)\d+",
            rf"\g<1>{effective}",
            self.command,
            count=1,
        )
        if n_subs:
            self.command = new_cmd
        return effective, MTL_PTP_INTERNAL_TIMEOUT

    def _dispatch_validate(self, fail_on_error: bool) -> bool:
        """Run :meth:`validate_results` with consistent soft-fail semantics."""
        try:
            return self.validate_results(fail_on_error=fail_on_error)
        except AssertionError:
            if fail_on_error:
                raise
            logger.info(
                "%s validation failed (fail_on_error=False); returning False",
                self.get_app_name(),
            )
            return False

    def _finalize_run(
        self,
        compliance,
        intent: CaptureIntent,
        fail_on_error: bool,
        *,
        integrity=NO_INTEGRITY,
        integrity_intents: Sequence[IntegrityIntent] = (),
    ) -> bool:
        """Evaluate compliance, integrity and validate_results, run unconditionally.

        A hard failure in one must never skip the others -- e.g. a real app
        crash must still be validated even when the capture also happens to
        be non-compliant. Each branch is caught independently, then
        re-raised once at the end if any failed and ``fail_on_error`` is set
        (each helper already records the pytest failure internally).

        Integrity is evaluated *before* ``_dispatch_validate`` deliberately:
        FFmpeg's ``validate_results()`` deletes the tracked RX output file
        (via ``_cleanup_output_files``) once its own check is done, so the
        integrity verdict must consume the file first -- this is what lets
        callers drop ``keep_output=True``.
        """
        compliance_ok, compliance_exc = True, None
        try:
            compliance_ok = compliance.evaluate(intent, fail_on_error)
        except AssertionError as e:
            compliance_ok, compliance_exc = False, e
        integrity_ok, integrity_excs = True, []
        for integrity_intent in integrity_intents:
            try:
                if not integrity.evaluate(integrity_intent, fail_on_error):
                    integrity_ok = False
            except AssertionError as e:
                integrity_ok = False
                integrity_excs.append(e)
        validate_ok, validate_exc = True, None
        try:
            validate_ok = self._dispatch_validate(fail_on_error)
        except AssertionError as e:
            validate_ok, validate_exc = False, e
        failures = [
            exc
            for exc in (compliance_exc, *integrity_excs, validate_exc)
            if exc is not None
        ]
        if fail_on_error and len(failures) == 1:
            raise failures[0]
        if fail_on_error and failures:
            details = "\n".join(f"- {failure}" for failure in failures)
            raise AssertionError(f"Multiple validation failures:\n{details}")
        return compliance_ok and integrity_ok and validate_ok

    def _run_proc_group(
        self,
        specs: list[ProcSpec],
        *,
        build: str,
        test_time: int,
        sleep_interval: float = 0,
        wall_clock_seconds: Optional[float] = None,
        proc_wait_timeout: Optional[float] = None,
        cleanup_host=None,
        after_first_start: Optional[Callable] = None,
        after_last_start: Optional[Callable] = None,
    ) -> list[ProcSpec]:
        """Start a group of processes, wait, stop, capture stdout. Generic.

        Two waiting strategies, picked by the caller:

        * ``wall_clock_seconds`` set: the orchestrator sleeps that long, then
          stops each unbounded spec (FFmpeg and GStreamer, whose RX and TX
          streams do not end by themselves). A ``bounded=True`` spec of such a
          run ends by itself after that stop, as the GStreamer fast metadata
          TX with its finite source: it is awaited for ``proc_wait_timeout``,
          else BOUNDED_WALL_CLOCK_WAIT_S, and never signalled before.
        * ``proc_wait_timeout`` set and no wall clock: each ``bounded=True``
          spec is awaited with that timeout (RxTxApp, whose command carries
          its own ``timeout N`` shell wrapper).

        A ``bounded`` spec ends by itself: by its timeout wrapper or its source.
        Stdout is read inside ``finally`` and assigned to ``spec.captured_output``;
        the live process handle is left on ``spec.proc``.

        ``after_first_start(first_proc)`` runs once after the first spec
        starts — used to arm netsniff capture without the helper having to
        know about it. ``after_last_start(last_proc)`` is the same hook for
        frameworks whose traffic only flows once *every* spec is up (FFmpeg
        starts RX first, TX second). Both hooks may block; the wall-clock
        wait below subtracts the time they consumed so the total run length
        stays ``wall_clock_seconds``.

        Side effects on ``self``: ``self._process`` is set to the first
        spec's process while the group runs (so legacy hooks that introspect
        it still work) and cleared in the finally block.
        """
        framework_name = self.get_app_name()
        try:
            started_at = time.time()
            for idx, spec in enumerate(specs):
                if idx and sleep_interval:
                    time.sleep(sleep_interval)
                logger.info(
                    "[%s] Starting %s: %s", framework_name, spec.label, spec.cmd
                )
                spec.proc = self.start_process(spec.cmd, build, test_time, spec.host)
                if idx == 0:
                    self._process = spec.proc
                    self._host = spec.host
                    if after_first_start is not None:
                        after_first_start(spec.proc)
            if after_last_start is not None:
                after_last_start(specs[-1].proc)

            if wall_clock_seconds is not None:
                remaining = max(0.0, wall_clock_seconds - (time.time() - started_at))
                logger.info(
                    "[%s] Running for %ds (wall clock), %.1fs remaining",
                    framework_name,
                    wall_clock_seconds,
                    remaining,
                )
                time.sleep(remaining)
            else:
                for spec in specs:
                    if not spec.bounded:
                        continue
                    try:
                        spec.proc.wait(timeout=proc_wait_timeout)
                    except Exception:
                        logger.warning(
                            "[%s] %s wait timed out; capturing partial output",
                            framework_name,
                            spec.label,
                        )
        finally:
            # Unbounded specs need an explicit stop ladder; bounded specs
            # already exited (timeout wrapper or proc.wait above).
            for spec in specs:
                if not spec.bounded and spec.proc is not None:
                    self._stop_unbounded_proc(spec.proc, spec.label)
            if wall_clock_seconds is not None:
                # A bounded spec of a wall-clock run ends by itself after the
                # stop of the others (a TX with a finite source): wait for it,
                # as the cleanup below signals what is still running.
                for spec in specs:
                    if spec.bounded and spec.proc is not None:
                        try:
                            spec.proc.wait(
                                timeout=proc_wait_timeout or BOUNDED_WALL_CLOCK_WAIT_S
                            )
                        except Exception:
                            logger.warning(
                                "[%s] %s did not end by itself",
                                framework_name,
                                spec.label,
                            )
            if cleanup_host is not None:
                # Drains every comm alias in MTL_APP_NAMES (incl. DPDK-renamed
                # RxTxApp_main). Single call covers ffmpeg + RxTxApp orphans.
                kill_stale_processes(cleanup_host)
            for spec in specs:
                spec.captured_output = self.capture_stdout(spec.proc, spec.label)
            self._process = None
        return specs

    def _stop_unbounded_proc(self, proc, label: str) -> None:
        """SIGINT → SIGKILL ladder for indefinitely-running processes.

        Reuses :meth:`_signal_and_wait` so DPDK applications get a chance to
        run ``rte_eal_cleanup()`` before being force-killed (otherwise the
        VFIO group fd leaks and ``nicctl disable_vf`` blocks).

        After SIGKILL, the kernel takes a moment to reap the process and the
        SSH-side ``proc.running`` poll may still return True briefly; we wait
        a few seconds so subsequent ``return_code`` reads do not raise
        :class:`mfd_connect.exceptions.RemoteProcessInvalidState`.
        """
        if proc is None:
            return
        graceful_s = self.params.get("stop_graceful_s", 10)
        if self._signal_and_wait(proc, signal.SIGINT, graceful_s):
            return
        logger.info(
            "[%s] %s did not exit on SIGINT after %ds; sending SIGKILL",
            self.get_app_name(),
            label,
            graceful_s,
        )
        # _signal_and_wait already polls until the process exits, so use it
        # for SIGKILL as well rather than fire-and-forget kill().
        if not self._signal_and_wait(
            proc, signal.SIGKILL, self.params.get("stop_term_s", 5)
        ):
            logger.warning(
                "[%s] %s still running after SIGKILL; return_code may be unavailable",
                self.get_app_name(),
                label,
            )

    def _cleanup_output_files(self, host) -> None:
        """Delete tracked per-test output files unless ``keep_output=True``.

        Subclasses populate ``self._output_files`` (e.g. in
        ``prepare_execution``) and call this from ``validate_results`` when
        the artifacts are no longer needed for downstream checks.
        """
        if self.params.get("keep_output"):
            return
        if not self._output_files or host is None:
            return
        try:
            run(f"rm -f {' '.join(self._output_files)}", host=host)
        except Exception as exc:  # pragma: no cover -- best-effort
            logger.info("Could not remove RX output files: %s", exc)

    def add_timeout(self, command: str, test_time: int, grace: int = None) -> str:
        """Wrap command with timeout if test_time provided.

        Args:
            command: Shell command to wrap
            test_time: Test duration in seconds
            grace: Grace period to add (default from params)

        Returns:
            Command wrapped with timeout
        """
        if grace is None:
            grace = self.params.get("timeout_grace", 10)

        # Extract internal --test_time to prevent premature timeout termination
        internal_test_time = None
        m = re.search(r"--test_time\s+(\d+)", command)
        if m:
            try:
                internal_test_time = int(m.group(1))
            except ValueError:
                internal_test_time = None

        effective_test_time = test_time or internal_test_time
        if internal_test_time and test_time and internal_test_time != test_time:
            logger.debug(
                f"Test time mismatch (execute={test_time}, command={internal_test_time}); using max"
            )
            effective_test_time = max(internal_test_time, test_time)
        elif internal_test_time and not test_time:
            effective_test_time = internal_test_time

        if effective_test_time and not command.strip().startswith("timeout "):
            return f"timeout {effective_test_time + grace} {command}"
        return command

    def extract_framerate(self, framerate_str, default: int = None) -> int:
        """Extract numeric framerate from various string or numeric forms (e.g. 'p25', '60')."""
        if default is None:
            default = self.params.get("default_framerate_numeric", 60)
        if isinstance(framerate_str, (int, float)):
            try:
                return int(framerate_str)
            except Exception:
                return default
        if not isinstance(framerate_str, str) or not framerate_str:
            return default
        if framerate_str.startswith("p") and len(framerate_str) > 1:
            num = framerate_str[1:]
        else:
            num = framerate_str
        try:
            return int(float(num))
        except ValueError:
            logger.warning(
                f"Could not parse framerate '{framerate_str}', defaulting to {default}"
            )
            return default

    def start_process(self, command: str, build: str, test_time: int, host):
        """Start a process on the specified host using mfd_connect.

        Returns a background process handle. The caller is responsible for
        calling proc.wait() after any concurrent work (e.g. netsniff capture).
        The handle is also stored as ``self._process`` for :meth:`stop_process`.
        """
        logger.info(f"Starting {self.get_app_name()} process...")
        buffer_val = self.params.get("process_timeout_buffer", 90)
        timeout = (test_time or 0) + buffer_val
        proc = run(command, host=host, cwd=build, timeout=timeout, background=True)
        self._process = proc
        self._host = host
        return proc

    def stop_process(self, host=None) -> None:
        """Stop this application's tracked process gracefully.

        Sends SIGINT first so that DPDK applications run their atexit
        handler and call ``rte_eal_cleanup()`` — which closes the VFIO
        group fd and releases the kernel-side refcount on the VFs.
        Skipping this step is the root cause of the long-standing
        ``nicctl disable_vf`` hang in ``vfio_unregister_group_dev``.

        Ladder:
            1. SIGINT  → wait up to ``graceful_s`` (default 10s) for clean exit.
            2. SIGTERM → wait up to additional ``term_s`` (default 5s).
            3. SIGKILL → last resort.
            4. :func:`kill_stale_processes` for any leftovers, then poll
               ``/dev/vfio/*`` until no process holds it (max ``vfio_idle_s``).

        Safe to call multiple times or when no process was started.
        """
        graceful_s = self.params.get("stop_graceful_s", 10)
        term_s = self.params.get("stop_term_s", 5)
        vfio_idle_s = self.params.get("stop_vfio_idle_s", 15)

        proc = self._process
        if proc is not None:
            try:
                if not self._signal_and_wait(proc, signal.SIGINT, graceful_s):
                    logger.info(
                        "Process did not exit on SIGINT after %ds, sending SIGTERM",
                        graceful_s,
                    )
                    if not self._signal_and_wait(proc, signal.SIGTERM, term_s):
                        logger.warning(
                            "Process did not exit on SIGTERM after %ds, sending SIGKILL "
                            "— VFIO refcount may leak",
                            term_s,
                        )
                        try:
                            proc.kill(wait=None, with_signal=signal.SIGKILL)
                        except Exception:
                            pass
            except Exception as e:
                logger.warning("Error during graceful stop: %s", e)
            self._process = None

        target_host = host or self._host
        if target_host is not None:
            kill_stale_processes(target_host)
            self._wait_vfio_idle(target_host, vfio_idle_s)

    @staticmethod
    def _safe_return_code(proc) -> int | None:
        """Return ``proc.return_code`` or ``None`` if it is not yet available.

        ``mfd_connect``'s ``return_code`` property raises
        :class:`RemoteProcessInvalidState` while the process is still running,
        and ``getattr(proc, 'return_code', None)`` does *not* swallow it.
        """
        if proc is None:
            return None
        try:
            return proc.return_code
        except Exception:  # incl. RemoteProcessInvalidState
            return None

    def _signal_and_wait(self, proc, sig, timeout_s: float) -> bool:
        """Send signal to *proc* and poll until exit or timeout. Returns True if exited."""
        try:
            proc.kill(wait=None, with_signal=sig)
        except Exception as e:
            logger.debug("Signal %s send failed: %s", sig, e)
            return False
        deadline = time.monotonic() + timeout_s
        while time.monotonic() < deadline:
            try:
                if not proc.running:
                    return True
            except Exception:
                # If we can't query state, assume it's still running.
                pass
            time.sleep(0.25)
        try:
            return not proc.running
        except Exception:
            return False

    @staticmethod
    def _wait_vfio_idle(host, timeout_s: float) -> bool:
        """Poll until no process holds /dev/vfio/<group> fds. Returns True if idle."""
        deadline = time.monotonic() + timeout_s
        while time.monotonic() < deadline:
            try:
                res = host.connection.execute_command(
                    "sudo lsof /dev/vfio/* 2>/dev/null | "
                    "awk 'NR>1 && $1 != \"vfio-pci\" {print}' | wc -l",
                    shell=True,
                    timeout=5,
                    expected_return_codes=None,
                )
                if (res.stdout or "0").strip() == "0":
                    return True
            except Exception:
                return False
            time.sleep(0.5)
        logger.warning(
            "VFIO still busy after %ds — disable_vf may block in kernel", timeout_s
        )
        return False

    def capture_stdout(self, process, process_name: str) -> str:
        """Capture stdout from mfd_connect process.

        Note: Must be called after process.wait() completes, as stdout_text
        is only available after the process finishes.

        Args:
            process: mfd_connect process object with stdout_text attribute
            process_name: Name for logging purposes

        Returns:
            Process stdout as string, or empty string if unavailable
        """
        try:
            output = process.stdout_text or ""
            if output:
                logger.debug(
                    f"{process_name} output (full, {len(output)} chars):\n{output}"
                )
            return output
        except AttributeError:
            logger.error(
                f"Process object missing stdout_text attribute for {process_name}"
            )
            return ""
        except Exception as e:
            logger.error(f"Error capturing output from {process_name}: {e}")
            return ""

    def get_case_id(self) -> str:
        """Generate test case identifier from call stack for logging."""
        try:
            import inspect

            frame = inspect.currentframe()
            while frame:
                if "test_" in frame.f_code.co_name:
                    return frame.f_code.co_name
                frame = frame.f_back
            return "unknown_test"
        except Exception:
            return "unknown_test"
