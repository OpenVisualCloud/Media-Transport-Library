# SPDX-License-Identifier: BSD-3-Clause
# Copyright(c) 2026 Intel Corporation
"""EBU LIST pcap-compliance capture + upload/poll/verdict, owned by one
``ComplianceSession`` object.

The ``pcap_capture`` fixture (tests/acceptance/conftest.py) is the single
entry point: it builds the underlying ``NetsniffRecorder`` and wraps it in a
``ComplianceSession``, which then owns the whole lifecycle -- arming the
capture, running the EBU verdict, and enforcing that a test which requested
compliance checking cannot silently skip it. Application adapters
(application_base.py) never touch ``NetsniffRecorder`` or the EBU client
directly; they only supply a ``CaptureIntent`` and call
``arm()``/``evaluate()`` on whatever the fixture handed them. Tests that
don't want compliance checking get ``NO_COMPLIANCE``, a no-op stand-in with
the same surface.
"""

import json
import logging
import time
from dataclasses import dataclass
from typing import TYPE_CHECKING, Optional, Protocol

import requests
from compliance.compliance_client import PcapComplianceClient, no_verdict_reason
from mfd_connect.exceptions import ConnectionCalledProcessError

from .csv_report import update_compliance_result
from .execute import log_fail
from .integrity import get_channel_number, get_sample_number
from .media_files import parse_fps_to_pformat

logger = logging.getLogger(__name__)

# Seconds to let a stream reach steady state before arming the pcap capture.
# ST 2110-21 conformance is a steady-state measurement, and MTL session/queue
# init plus PTP epoch alignment take several seconds before the first RTP
# packet -- arming capture too early pulls startup transients into the
# compliance window and causes spurious VRX failures.
CAPTURE_SETTLE_TIME = 12

# How many times to analyse an uploaded capture before concluding that it really
# holds no stream. EBU LIST occasionally drops an ingest: its pre-processor logs
# "Processing time: 0.000 s" and "Added 0 new streams", then marks the pcap
# analyzed, so the empty report is terminal and polling longer cannot recover it.
# Re-analysing the capture already on the analyser recovers it -- observed to fix
# every dropped ingest seen so far -- so retry that before failing the test.
_ANALYSIS_ATTEMPTS = 3


def _video_streams(report: dict) -> list[dict]:
    """Return every ``media_type == "video"`` stream in an EBU LIST report."""
    return [s for s in (report.get("streams") or []) if s.get("media_type") == "video"]


def _wide_video_streams(report: dict) -> list[dict]:
    """Return video streams whose ST 2110-21 VRX/Cinst compliance tier is "wide".

    EBU LIST classifies each video stream's overall timing compliance as
    ``narrow_linear``, ``narrow``, or ``wide`` in
    ``stream.global_video_analysis.compliance`` (the worse of the per-stream
    ``cinst``/``vrx`` sub-verdicts). This is independent of
    ``media_specific.schedule`` ('linear'/'gapped') -- a stream can be
    schedule=linear and still only be "wide" compliant, so schedule must not
    be used as a proxy for this tier.
    """
    return [
        s
        for s in _video_streams(report)
        if s.get("global_video_analysis", {}).get("compliance") == "wide"
    ]


# EBU LIST's own packing_mode enum (pi-list cpp/libs/st2110/lib/include/ebu/
# list/st2110/d20/video_description.h: `enum class packing_mode_t { unknown,
# general, block }`, serialized to JSON as the plain underlying int -- 0, 1, 2
# respectively) is UNRELATED to MTL's ST20_PACKING_{BPM,GPM,GPM_SL} enum
# ordering (BPM=0, GPM=1, GPM_SL=2 in include/st20_api.h) despite the
# superficial name overlap. EBU LIST's packing_mode_analyzer
# (cpp/libs/st2110/lib/src/ebu/list/st2110/d20/packing_mode_analyzer.cpp)
# defaults to `block` and only flips to `general` when it sees an SRD
# (payload) length, other than the marker packet, that is not a multiple of
# 180 bytes -- it cannot distinguish MTL's GPM from GPM_SL (both are "general"
# to an outside observer), so both map to the same expected value here.
_PACKING_TO_EBU_MODE = {
    "BPM": 2,  # packing_mode_t::block
    "GPM": 1,  # packing_mode_t::general
    "GPM_SL": 1,  # packing_mode_t::general (EBU LIST has no separate single-line value)
}


def _resolution_mismatch_streams(
    report: dict, expected_width, expected_height
) -> list[dict]:
    """Return video streams whose EBU LIST width/height disagree with the expected resolution.

    *expected_width*/*expected_height* are the MTL ``width``/``height`` config
    values, checked independently -- a stream where only one dimension was
    analyzed (the other missing/``None`` in the report) is inconclusive for
    that dimension, not a mismatch, mirroring every other check in this
    module's "missing data is not a defect" convention.
    """
    if not expected_width and not expected_height:
        return []
    mismatches = []
    for s in _video_streams(report):
        media_specific = s.get("media_specific", {})
        width = media_specific.get("width")
        height = media_specific.get("height")
        width_mismatch = (
            expected_width and width is not None and width != expected_width
        )
        height_mismatch = (
            expected_height and height is not None and height != expected_height
        )
        if width_mismatch or height_mismatch:
            mismatches.append(s)
    return mismatches


# NTSC frame rates are truncated for their MTL ``pXX``/``iXX`` label (e.g.
# 59.94 -> "p59", never "p59.94" -- see media_files.py's fps_to_framerate_field)
# while EBU LIST reports the true rate as an exact rational (verified against
# pi-list cpp/libs/core/lib/src/ebu/list/core/math/fraction.h's
# to_string(fraction_t): integer rates serialize as a bare int string,
# fractional ones as "num/den", e.g. "60000/1001" for 59.94). Comparing the
# truncated label against the exact rate directly would flag every NTSC
# stream as a false mismatch.
_NTSC_TRUNCATED_TO_EXACT_RATE = {
    23: 24000 / 1001,
    29: 30000 / 1001,
    59: 60000 / 1001,
    119: 120000 / 1001,
}

_FRAMERATE_TOLERANCE = 0.01


def _parse_ebu_rate(rate) -> Optional[float]:
    """Parse EBU LIST's ``media_specific.rate`` (int, bare-int string, or "num/den" string)."""
    if isinstance(rate, (int, float)):
        return float(rate)
    text = str(rate)
    numerator, sep, denominator = text.partition("/")
    return float(numerator) / float(denominator) if sep else float(numerator)


def _framerate_mismatch_streams(report: dict, expected_framerate) -> list[dict]:
    """Return video streams whose EBU LIST ``rate`` disagrees with *expected_framerate*.

    *expected_framerate* is the MTL ``framerate`` config value (e.g.
    ``"p25"``/``"i50"``/``"p59"``); only the numeric part is compared against
    EBU LIST's ``media_specific.rate``, since EBU LIST reports scan type
    separately (``media_specific.scan_type``). NTSC labels are mapped to
    their exact rational rate via ``_NTSC_TRUNCATED_TO_EXACT_RATE`` before
    comparing (with ``_FRAMERATE_TOLERANCE`` slack for floating-point
    rounding). Returns an empty list when no numeric part can be parsed
    (nothing to check against).
    """
    if not expected_framerate:
        return []
    digits = "".join(c for c in str(expected_framerate) if c.isdigit())
    if not digits:
        return []
    expected_int = int(digits)
    expected_rate = _NTSC_TRUNCATED_TO_EXACT_RATE.get(expected_int, float(expected_int))
    mismatches = []
    for s in _video_streams(report):
        rate = s.get("media_specific", {}).get("rate")
        if rate is None:
            continue
        try:
            observed_rate = _parse_ebu_rate(rate)
        except (ValueError, ZeroDivisionError):
            continue
        if abs(observed_rate - expected_rate) > _FRAMERATE_TOLERANCE:
            mismatches.append(s)
    return mismatches


def _packing_mismatch_streams(report: dict, expected_packing) -> list[dict]:
    """Return video streams whose EBU LIST packing_mode disagrees with *expected_packing*.

    *expected_packing* is the MTL ``packing`` config value ("BPM"/"GPM"/
    "GPM_SL"); see ``_PACKING_TO_EBU_MODE`` for the verified mapping to EBU
    LIST's own ``packing_mode`` values. Streams with no ``packing_mode`` in
    the report (analysis inconclusive) are not treated as a mismatch -- only
    a definite disagreement is. Returns an empty list when *expected_packing*
    isn't a recognized value (nothing to check against).
    """
    expected_mode = _PACKING_TO_EBU_MODE.get(expected_packing)
    if expected_mode is None:
        return []
    return [
        s
        for s in _video_streams(report)
        if s.get("media_specific", {}).get("packing_mode") not in (None, expected_mode)
    ]


@dataclass
class CaptureIntent:
    """Everything a :class:`ComplianceSession` needs from a running Application.

    Built by ``Application.capture_intent()`` from ``self.params`` so this
    module never reaches into Application internals directly -- the
    Application/session boundary is exactly this dataclass.
    """

    dst_ips: tuple[str, ...]
    capture_time: int
    settle_time: int = CAPTURE_SETTLE_TIME
    ptp_wait: int = 0
    packing: Optional[str] = None
    pacing: Optional[str] = None
    width: Optional[int] = None
    height: Optional[int] = None
    framerate: Optional[str] = None
    expected_video_streams: int = 1
    # What an st30p session sends; None for any other session type.
    audio_format: Optional[str] = None
    audio_channels: Optional[list] = None
    audio_sampling: Optional[str] = None
    audio_ptime: Optional[str] = None
    # "IP:PORT" of each ST 2110-41 stream. EBU LIST does not parse ST 2110-41,
    # so with one or more the ST 2110-41 wire check gives the verdict.
    fast_metadata_streams: tuple[str, ...] = ()


# MTL audio_format/audio_sampling -> EBU LIST's media_specific.encoding and
# .sampling, the only values pi-list cpp/libs/core/lib/src/ebu/list/core/
# media/audio/sampling.cpp parses. PCM8 has no encoding there -- see
# unparsable_reason().
_AUDIO_FORMAT_TO_EBU_ENCODING = {"PCM16": "L16", "PCM24": "L24"}
_AUDIO_SAMPLING_TO_EBU = {"48kHz": "48000", "96kHz": "96000"}


def _ebu_audio_description(intent: CaptureIntent) -> Optional[dict]:
    """The EBU LIST ``media_specific`` of the audio *intent* sends, or None.

    None when *intent* holds no st30p session, or one LIST cannot describe.
    """
    encoding = _AUDIO_FORMAT_TO_EBU_ENCODING.get(intent.audio_format)
    sampling = _AUDIO_SAMPLING_TO_EBU.get(intent.audio_sampling)
    if not encoding or not sampling:
        return None
    samples = get_sample_number(intent.audio_sampling, intent.audio_ptime)
    return {
        "encoding": encoding,
        "sampling": sampling,
        "number_channels": get_channel_number(intent.audio_channels[0]),
        # Milliseconds, printed the way LIST prints them (std::to_string).
        "packet_time": f"{samples * 1000 / int(sampling):.6f}",
    }


class ComplianceCheck(Protocol):
    """Shared surface of :class:`ComplianceSession` and its null-object stand-in.

    Enforces, at type-check time, that ``_NullComplianceSession`` cannot
    silently drift out of parity with the real session as the surface grows.
    """

    enabled: bool

    def skip(self, reason: str) -> None: ...

    def arm(self, intent: CaptureIntent) -> None: ...

    def evaluate(self, intent: CaptureIntent, fail_on_error: bool = True) -> bool: ...

    def close(self, enforce_dispatch: bool = True) -> None: ...


class ComplianceSession:
    """Owns one capture and its EBU LIST compliance verdict for one test.

    Created only by the ``pcap_capture`` fixture (tests/acceptance/conftest.py),
    which builds the underlying ``NetsniffRecorder`` and this wrapper
    together. Tests that don't want compliance checking get ``NO_COMPLIANCE``
    instead, a no-op stand-in sharing this class's public surface
    (``enabled``/``skip``/``arm``/``evaluate``/``close``).
    """

    def __init__(
        self,
        recorder,
        ebu_server: dict,
        mtl_path,
        node_id: str,
        allow_wide: bool = False,
    ):
        self._recorder = recorder
        self.ebu_server = ebu_server
        self.mtl_path = mtl_path
        self.node_id = node_id
        self.allow_wide = allow_wide
        self._skip_reason: Optional[str] = None
        self._evaluated = False
        # The fixture sets it False when the capture clock is not on TAI.
        self.capture_on_tai = True
        # The ST 2110-41 wire check result of each stream, "IP:PORT": dict.
        self.fast_metadata_results: dict[str, dict] = {}
        self._remove_pcap_at_close = False

    @property
    def pcap_file(self) -> Optional[str]:
        """The capture file on the capture host, None before a capture."""
        return self._recorder.pcap_file

    @property
    def enabled(self) -> bool:
        """False once :meth:`skip` has been called; capture/verdict become no-ops."""
        return self._skip_reason is None

    def skip(self, reason: str) -> None:
        """Opt out of compliance checking for this test at runtime.

        Must be called before ``execute_test()``. Stops any capture in
        progress and satisfies the evaluated-exactly-once invariant, since a
        skipped test has nothing left to evaluate. Raises ``RuntimeError`` if
        called after the verdict already ran -- a silent no-op there would
        look like it worked while leaving the real verdict unaffected.
        """
        if self._evaluated:
            raise RuntimeError(
                "pcap_capture.skip() called after the compliance verdict "
                "already ran -- call skip() before execute_test()."
            )
        self._skip_reason = reason
        self._evaluated = True
        self._recorder.stop()
        logger.info("Compliance capture skipped: %s", reason)

    def arm(self, intent: CaptureIntent) -> None:
        """Wait for steady state, then start the capture. No-op when skipped."""
        if not self.enabled:
            return
        try:
            if intent.ptp_wait:
                logger.info(
                    "Waiting %ds for PTP sync before netsniff capture",
                    intent.ptp_wait,
                )
                time.sleep(intent.ptp_wait)
            # ST 2110-21 is a steady-state conformance measurement. The first
            # frames of a session carry startup transients (MTL session/
            # framebuffer init, first-touch page faults on the source file,
            # producer thread placement) that are not representative and
            # would otherwise dominate a short capture.
            if intent.settle_time:
                logger.info(
                    "Waiting %ds for stream to settle before capture",
                    intent.settle_time,
                )
                time.sleep(intent.settle_time)
            if not intent.dst_ips:
                logger.warning("No destination IP available for netsniff capture")
                return
            # One pcap holds every stream, so the packet budget -- sized for
            # one stream's frame count -- has to cover all replicas too.
            if self._recorder.packets_capture is not None:
                self._recorder.packets_capture *= max(1, intent.expected_video_streams)
            self._recorder.update_filter(dst_ip=intent.dst_ips)
            self._recorder.capture(capture_time=intent.capture_time)
            logger.info(
                "Started netsniff-ng capture for destination IP %s",
                ", ".join(intent.dst_ips),
            )
        except Exception as e:
            logger.warning("netsniff capture setup failed: %s", e)

    def evaluate(self, intent: CaptureIntent, fail_on_error: bool = True) -> bool:
        """Run (or skip) the EBU compliance verdict for this session.

        A test that requests the ``pcap_capture`` fixture REQUIRES a real
        compliance verdict unless it explicitly opted out via :meth:`skip`
        or ``capture_cfg.enable: false`` -- a missing ``ebu_server`` or a
        capture that failed to produce a pcap file are hard compliance
        failures, never a silent pass. Returns True when compliant, skipped,
        or not applicable. A failure -- non-compliant, unconfigured, or
        analyzed with no verdict at all -- returns False when
        ``fail_on_error`` is False and raises ``AssertionError`` when it is
        True.
        """
        self._evaluated = True
        if not self.enabled:
            return True
        try:
            if intent.fast_metadata_streams:
                if intent.expected_video_streams or intent.audio_format:
                    logger.warning(
                        "No EBU LIST verdict: the capture holds fast metadata, so "
                        "only the ST 2110-41 wire check judges it"
                    )
                self._fast_metadata_verdict(intent, fail_on_error)
                return True
            if not self.ebu_server:
                self._fail(
                    "Compliance check required (test uses the pcap_capture "
                    "fixture and did not opt out) but ebu_server is not "
                    "configured in test_config.yaml -- cannot verify EBU "
                    "compliance for this test. Configure capture_cfg (a 2nd "
                    "NIC PF for netsniff-ng) and ebu_server, or set "
                    "capture_cfg.enable: false / call pcap_capture.skip(...) "
                    "to explicitly opt out.",
                    fail_on_error,
                )
            if not self._recorder.pcap_file:
                self._fail(
                    "Compliance check required but PCAP capture failed to "
                    "produce a file (netsniff-ng did not start) -- cannot "
                    "verify EBU compliance for this test.",
                    fail_on_error,
                )
            # pacing="wide" (ST21_PACING_WIDE) deliberately widens MTL's
            # VRX/Cinst tolerance, so EBU LIST legitimately reports "wide"
            # (not narrow/narrow_linear) compliance for these streams -- that
            # is the requested behavior, not a defect. Correlate
            # automatically here so no test needs to set allow_wide by hand;
            # ``@pytest.mark.allow_wide_compliance`` (read by the
            # ``pcap_capture`` fixture) stays available for other legitimate
            # wide cases.
            allow_wide = self.allow_wide or intent.pacing == "wide"
            self._verdict(intent, allow_wide=allow_wide, fail_on_error=fail_on_error)
            return True
        except AssertionError:
            if fail_on_error:
                raise
            logger.info("Compliance check failed (fail_on_error=False); continuing")
            return False

    def close(self, enforce_dispatch: bool = True) -> None:
        """Stop the capture and enforce the evaluated-exactly-once invariant.

        Called from the ``pcap_capture`` fixture's teardown. The real
        upload/poll/verdict runs during the call phase via :meth:`evaluate`;
        this only catches a test that requested the fixture but never called
        it at all -- a required compliance check must not be silently
        skippable that way either.

        *enforce_dispatch* is False when the test already failed before the
        verdict could run: the check legitimately never got its turn, and
        reporting it as "never dispatched" would bury the real failure under
        a second, misleading one.
        """
        self._recorder.stop()
        if self._remove_pcap_at_close:
            self._remove_pcap()
        if not self._evaluated and enforce_dispatch:
            log_fail(
                "Compliance check required (test uses the pcap_capture "
                "fixture) but execute_test() never dispatched it -- ensure "
                "the test calls execute_test(compliance=pcap_capture, ...) "
                "or pcap_capture.skip(...)."
            )

    def _wire_check(self, args: str) -> Optional[list]:
        """Run mtl_engine/st2110_41_pcap.py on the capture host; its JSON output."""
        res = self._recorder.host.connection.execute_command(
            f"python3 -m mtl_engine.st2110_41_pcap '{self._recorder.pcap_file}' {args}",
            cwd=f"{self.mtl_path}/tests/acceptance",
            expected_return_codes=None,
        )
        try:
            return json.loads(res.stdout)
        except ValueError:
            logger.warning(
                "ST 2110-41 wire check output: %s %s", res.stdout, res.stderr
            )
            return None

    def _fast_metadata_verdict(
        self, intent: CaptureIntent, fail_on_error: bool
    ) -> None:
        """Check each ST 2110-41 stream of the capture: K1-K7 of st2110_41_pcap.py.

        The capture stays on the host until close(), for rtp_timestamps().
        """
        if not self._recorder.pcap_file:
            self._fail(
                "ST 2110-41 wire check required but PCAP capture failed to "
                "produce a file (netsniff-ng did not start)",
                fail_on_error,
            )
        self._remove_pcap_at_close = True
        dsts = " ".join(f"--dst {s}" for s in intent.fast_metadata_streams)
        timescale = "tai" if self.capture_on_tai else "first"
        # The stop time ends the K1 tail gap: the capture holds this run only.
        # A capture of a packet count stops at its last packet, a timed one
        # needs its stop time.
        end_ns = self._recorder.end_ns
        if end_ns is None and self._recorder.packets_capture is None:
            self._fail(
                "K1 ST 2110-41:2024 §5.1 (p5): the timed capture has no stop time "
                "(phc_ctl get failed), so its tail gap cannot be checked",
                fail_on_error,
            )
        end = f" --capture-end-ns {end_ns}" if end_ns is not None else ""
        data = self._wire_check(f"{dsts} --timescale {timescale}{end} --json")
        if data is None:
            self._fail("the ST 2110-41 wire check gave no result", fail_on_error)
        self.fast_metadata_results = {r["stream"]: r for r in data}
        errors = [f"{r['stream']}: {e}" for r in data for e in r["errors"]]
        for r in data:
            logger.info(
                "ST 2110-41 wire check of %s: %s, %d packets, %d items%s",
                r["stream"],
                "PASS" if r["ok"] else "FAIL",
                r["packets"],
                r["items"],
                "".join(f"\n  warning: {w}" for w in r["warnings"]),
            )
        if errors:
            self._fail(
                "ST 2110-41 wire check failed: " + "; ".join(errors), fail_on_error
            )
        update_compliance_result(self.node_id, "Pass")

    def rtp_timestamps(self, streams) -> dict[str, list[list[int]]]:
        """[capture ns, RTP timestamp] at each timestamp change of each stream.

        *streams* holds "IP:PORT" keys of any media type. It reads the capture
        that the ST 2110-41 verdict kept, so call it after execute_test().
        """
        if not self._remove_pcap_at_close:
            raise RuntimeError("rtp_timestamps() needs the capture of an FMD verdict")
        dsts = " ".join(f"--dst {s}" for s in streams)
        data = self._wire_check(f"{dsts} --rtp-timestamps")
        if data is None:
            raise AssertionError("the RTP timestamp read of the capture gave no result")
        return {r["stream"]: r["timestamps"] for r in data}

    def _remove_pcap(self) -> None:
        # The capture belongs to root, see _fetch_report().
        try:
            self._recorder.host.connection.execute_command(
                f"sudo rm -f '{self._recorder.pcap_file}'"
            )
        except ConnectionCalledProcessError as e:
            logger.warning(f"Failed to remove pcap file: {e}")

    def _fail(self, msg: str, fail_on_error: bool) -> None:
        update_compliance_result(self.node_id, "Fail")
        if fail_on_error:
            log_fail(msg)
        else:
            logger.info("Compliance soft-fail (fail_on_error=False): %s", msg)
        raise AssertionError(msg)

    def _verdict(
        self, intent: CaptureIntent, *, allow_wide: bool, fail_on_error: bool
    ) -> None:
        """Upload ``self._recorder.pcap_file`` to the EBU LIST analyser and verify compliance.

        Raises ``AssertionError`` when the capture is not compliant, when a
        video stream is only ST 2110-21 "wide" compliant (not narrow/
        narrow_linear) and ``allow_wide`` is False, or when a video stream's
        EBU LIST ``packing_mode``/resolution/framerate
        disagrees with the configured MTL values (all always checked, no
        opt-out marker, since a mismatch means the stream isn't actually
        using the requested wire format). Narrow (or narrow linear) is the
        expected default for MTL; a "wide" verdict most often means the
        capture PF and the primary/TX PF are not properly PTP-synchronized
        (sync the system clock to the capturing NIC's PHC via phc2sys before
        capture).

        Sampling and colour depth are not checked: EBU LIST 2.2 does not
        detect them and reports YCbCr-4:2:2 10-bit for every video stream
        (pi-list cpp/libs/st2110/lib/src/ebu/list/st2110/d20/
        video_format_detector.cpp).

        When ``fail_on_error`` is True, also records a hard pytest failure
        via ``log_fail``; when False, only logs at INFO so soft-fail callers
        (binary-search/performance loops) can continue without a forced
        abort. Removes the pcap file after upload regardless of the verdict.
        """
        report = self._fetch_report(fail_on_error, _ebu_audio_description(intent))
        self._apply_checks(report, intent, allow_wide, fail_on_error)

    def _fetch_report(self, fail_on_error: bool, audio: Optional[dict] = None) -> dict:
        """Upload ``self._recorder.pcap_file`` and return its EBU LIST report.

        *audio* is the ``media_specific`` the audio streams were sent with;
        LIST analyses them as that, not as what it guessed from the packets.

        Raises ``AssertionError`` (via :meth:`_fail`) on any transport
        failure -- the upload command failing, its output not containing the
        expected UUID marker, the report remaining unavailable/not analyzed
        after polling, or LIST failing to re-analyse the audio streams as
        *audio*. Also raises on both analyzed outcomes that are not a
        pass: a non-compliance verdict, and a report carrying no verdict at
        all because the capture held no streams (see
        :func:`no_verdict_reason`) -- the latter only after re-analysing the
        capture, see :data:`_ANALYSIS_ATTEMPTS`. Removes the pcap file
        afterward regardless of outcome.
        """
        capturer = self._recorder
        ebu_ip = self.ebu_server.get("ebu_ip", None)
        ebu_login = self.ebu_server.get("user", None)
        ebu_passwd = self.ebu_server.get("password", None)
        ebu_proxy = self.ebu_server.get("proxy", None)
        proxy_cmd = f" --proxy {ebu_proxy}" if ebu_proxy else ""
        try:
            # The password goes over stdin, not in the argument list: mfd_connect
            # logs every command it runs at CMD level, and these logs are the
            # pytest artifact of a public CI run.
            compliance_upl = capturer.host.connection.execute_command(
                "python3 ./tests/acceptance/compliance/upload_pcap.py"
                f" --ip {ebu_ip}"
                f" --user {ebu_login}"
                " --password-stdin"
                f" --pcap '{capturer.pcap_file}'{proxy_cmd}",
                cwd=f"{str(self.mtl_path)}",
                input_data=f"{ebu_passwd}\n",
            )
            if compliance_upl.return_code != 0:
                self._fail(
                    f"PCAP upload to EBU LIST failed: {compliance_upl.stderr}",
                    fail_on_error,
                )
            try:
                uuid = compliance_upl.stdout.split(">>>UUID: ")[1].strip()
            except IndexError:
                self._fail(
                    "PCAP upload to EBU LIST succeeded but its output did not "
                    f"contain a UUID marker: {compliance_upl.stdout!r}",
                    fail_on_error,
                )
            logger.debug(f"PCAP successfully uploaded to EBU LIST with UUID: {uuid}")
            uploader = PcapComplianceClient(
                ebu_ip=ebu_ip,
                user=ebu_login,
                password=ebu_passwd,
                pcap_id=uuid,
                proxies={"http": ebu_proxy, "https": ebu_proxy},
            )
            report = uploader.download_report()
            for attempt in range(2, _ANALYSIS_ATTEMPTS + 1):
                # Only the analyzed-but-empty report is the dropped ingest this
                # recovers. An unavailable one means nothing was analyzed at all
                # -- a down or backlogged analyser -- which re-analysing the
                # same file cannot change.
                if not report or report.get("streams"):
                    break
                logger.warning(
                    "EBU LIST found no streams in PCAP UUID %s; re-analysing the "
                    "capture already on the analyser (attempt %d/%d)",
                    uuid,
                    attempt,
                    _ANALYSIS_ATTEMPTS,
                )
                report = uploader.reanalyze(report)
            if not report:
                # Only this site knows the UUID; no_verdict_reason cannot cite it.
                self._fail(
                    "EBU LIST report unavailable or not analyzed after polling "
                    f"for PCAP UUID {uuid}; compliance was not evaluated",
                    fail_on_error,
                )
            if audio:
                try:
                    report = uploader.reanalyze_audio(report, audio)
                except requests.RequestException as e:
                    self._fail(
                        "EBU LIST did not re-analyse the audio streams of PCAP "
                        f"UUID {uuid} ({e}); compliance was not evaluated",
                        fail_on_error,
                    )
            result, report = uploader.check_compliance(report)
            if not result:
                logger.info(f"Compliance report: {report}")
                self._fail(
                    no_verdict_reason(report)
                    or "EBU LIST analyzed the PCAP and reported non-compliance",
                    fail_on_error,
                )
            return report
        finally:
            # netsniff-ng captures under sudo, so the pcap belongs to root.
            # The default pcap_dir is /tmp, which is sticky, and there the
            # unprivileged test account cannot unlink a root-owned file --
            # every run would leave its capture behind and eventually fill
            # the filesystem with multi-gigabyte pcaps.
            self._remove_pcap()

    def _apply_checks(
        self, report: dict, intent: CaptureIntent, allow_wide: bool, fail_on_error: bool
    ) -> None:
        """Compare *report* against *intent*'s expected wire format; raises on the first mismatch.

        A pure function of ``(report, intent)`` plus the ``allow_wide``/
        ``fail_on_error`` policy knobs -- no network I/O, so it is directly
        unit-testable against a saved EBU LIST report.
        """
        node_id = self.node_id
        video_streams = _video_streams(report)
        logger.info(
            "EBU LIST analysed %d video stream(s); expected %d across %d destination(s)",
            len(video_streams),
            intent.expected_video_streams,
            len(intent.dst_ips),
        )
        if len(video_streams) != intent.expected_video_streams:
            self._fail(
                "PCAP compliance check failed: EBU LIST analysed "
                f"{len(video_streams)} video stream(s) for "
                f"{intent.expected_video_streams} expected stream(s) across "
                f"destination(s) {', '.join(intent.dst_ips)}",
                fail_on_error,
            )
        wide_streams = _wide_video_streams(report)
        if wide_streams and not allow_wide:
            msg = (
                f"PCAP compliance check failed: {len(wide_streams)} video "
                "stream(s) are only ST 2110-21 'wide' compliant (not "
                "narrow/narrow_linear). This usually means the capture PF "
                "and the primary/TX PF are not properly PTP-synchronized -- "
                "sync the system clock to the capturing NIC's PHC (phc2sys) "
                'before capture. If pacing="wide" wasn\'t configured for '
                "this test but wide compliance is still expected/acceptable, "
                "mark it with @pytest.mark.allow_wide_compliance."
            )
            self._fail(msg, fail_on_error)

        packing_mismatch = _packing_mismatch_streams(report, intent.packing)
        if packing_mismatch:
            observed = packing_mismatch[0].get("media_specific", {}).get("packing_mode")
            msg = (
                f"PCAP compliance check failed: {len(packing_mismatch)} video "
                f"stream(s) report an EBU LIST packing_mode that disagrees with "
                f"the configured packing={intent.packing!r} (observed packing_mode="
                f"{observed!r}) -- the stream is not actually using the requested "
                "packing mode on the wire."
            )
            self._fail(msg, fail_on_error)

        resolution_mismatch = _resolution_mismatch_streams(
            report, intent.width, intent.height
        )
        if resolution_mismatch:
            observed_specific = resolution_mismatch[0].get("media_specific", {})
            observed = (
                f"{observed_specific.get('width')}x{observed_specific.get('height')}"
            )
            msg = (
                f"PCAP compliance check failed: {len(resolution_mismatch)} video "
                f"stream(s) report a resolution that disagrees with the configured "
                f"{intent.width}x{intent.height} (observed {observed}) -- the stream "
                "is not actually transporting the requested resolution on the wire."
            )
            self._fail(msg, fail_on_error)

        framerate_mismatch = _framerate_mismatch_streams(report, intent.framerate)
        if framerate_mismatch:
            observed = framerate_mismatch[0].get("media_specific", {}).get("rate")
            msg = (
                f"PCAP compliance check failed: {len(framerate_mismatch)} video "
                f"stream(s) report a frame rate that disagrees with the configured "
                f"framerate={intent.framerate!r} (observed rate={observed!r}) -- the "
                "stream is not actually running at the requested frame rate on the "
                "wire."
            )
            self._fail(msg, fail_on_error)

        if wide_streams:
            update_compliance_result(node_id, "Pass (wide)")
            logger.warning(
                "PCAP compliance check passed with wide compliance on "
                "%d video stream(s) (allowed via pacing='wide' or "
                "@pytest.mark.allow_wide_compliance)",
                len(wide_streams),
            )
        else:
            update_compliance_result(node_id, "Pass")
            logger.info("PCAP compliance check passed (narrow/narrow_linear)")


class _NullComplianceSession:
    """No-op stand-in used when capture is disabled (config opt-out or 8K skip)."""

    enabled = False
    pcap_file = None
    fast_metadata_results: dict = {}

    def skip(self, reason: str) -> None:
        pass

    def arm(self, intent: CaptureIntent) -> None:
        pass

    def evaluate(self, intent: CaptureIntent, fail_on_error: bool = True) -> bool:
        return True

    def close(self, enforce_dispatch: bool = True) -> None:
        pass


if TYPE_CHECKING:
    # Static-only proof that both classes implement ComplianceCheck's full
    # surface -- a mypy/pyright run fails here (not just at a call site) the
    # moment either class drifts out of parity. No runtime cost/effect.
    _null_check: ComplianceCheck = _NullComplianceSession()
    _session_check: ComplianceCheck = ComplianceSession(None, {}, None, "")

NO_COMPLIANCE = _NullComplianceSession()


# Media EBU LIST 2.2.2 cannot judge. All three cases are limits of the analyser,
# not of MTL: the stream is transmitted correctly and only the verdict is dropped.
#
# 8K it does not parse at all. 119.88 fps it mis-detects, because it derives the
# rate from two inter-frame RTP timestamp deltas as Rate(180000, d1 + d2), which
# needs 180000/fps to be a whole number of 90 kHz ticks; 119.88 needs 1501.5, so
# it reports 90000/751 and judges every frame-grid measure against the wrong
# grid. Adding 120000/1001 to rate_calculator.cpp upstream retires that entry.
# 23.976 needs 7507.5 ticks for the same reason but upstream already escapes it,
# so do not widen this to every fractional rate -- i720p23 would lose a verdict
# it passes today.
#
# PCM8 it has no encoding for: ST 2110-30 defines L16 and L24 only, and so does
# LIST. It reads PCM8 stereo as L16 mono and PCM8 mono as no audio at all, so
# a PCM8 verdict is only ever on a stream LIST misread.
UNPARSABLE_WIDTH = 7680
UNPARSABLE_HEIGHT = 4320
UNPARSABLE_FPS = ("p119",)
UNPARSABLE_AUDIO_FORMATS = ("PCM8",)


def unparsable_reason(media_info: Optional[dict]) -> Optional[str]:
    """Why EBU LIST 2.2.2 cannot judge *media_info*, or None if it can.

    *media_info* is a :mod:`mtl_engine.media_files` entry (the first half of the
    ``media_file`` fixture's tuple) of any media type: st20p, st30p and st40
    all use this. An fps it cannot read means "no known
    limitation" rather than an error -- this decides whether a verdict is taken
    at all, so an analyser gap must not become a test error.
    """
    if not media_info:
        return None

    width = media_info.get("width", 0)
    height = media_info.get("height", 0)
    if width >= UNPARSABLE_WIDTH or height >= UNPARSABLE_HEIGHT:
        return f"EBU LIST 2.2.2 does not support 8K ({width}x{height})"

    try:
        fps = parse_fps_to_pformat(media_info.get("fps"))
    except (ValueError, ZeroDivisionError, TypeError):
        fps = media_info.get("fps")  # already a pXX label, or unreadable
    if fps in UNPARSABLE_FPS:
        return "EBU LIST 2.2.2 mis-detects 119.88 fps as 90000/751"

    if media_info.get("format") in UNPARSABLE_AUDIO_FORMATS:
        return "EBU LIST 2.2.2 has no encoding for PCM8, only for L16 and L24"

    return None
