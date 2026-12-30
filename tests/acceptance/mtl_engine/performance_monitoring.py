# SPDX-License-Identifier: BSD-3-Clause
# Copyright(c) 2026 Intel Corporation

"""Performance monitoring utilities for MTL tests — FPS, frames, throughput, cores."""

import logging
import re
import statistics

logger = logging.getLogger(__name__)

# Default FPS monitoring configuration
FPS_TOLERANCE_PCT = 0.99  # 99% of requested FPS required for pass
# MTL dumps stats every 10 s and the first/last dumps are discarded as partial,
# so 4 samples needs a run of roughly 70 s or more.
FPS_MIN_STEADY_SAMPLES = 4  # Refuse to judge a run on fewer stat dumps than this

# What RxTxApp prints, once, when a session's source no longer fits in
# hugepages and it reads through mmap() instead (tx_st20p_app.c).
HUGEPAGE_FALLBACK_MARKER = "source malloc on hugepage fail"

# Shared timestamp regex (compiled once)
_TS_RE = re.compile(r"MTL:\s+(\d{4}-\d{2}-\d{2}\s+\d{2}:\d{2}:\d{2}),?")
# The banners that stat_dump() prints at the start and the end of each stat dump
# (lib/src/mt_stat.c).
DUMP_START = "M T    D E V   S T A T E"
DUMP_END = "E N D    S T A T E"


def parse_cpus(text: str) -> list[int]:
    cpus = []
    for part in filter(None, text.strip().split(",")):
        lo, _, hi = part.partition("-")
        cpus.extend(range(int(lo), int(hi or lo) + 1))
    return cpus


def format_cpus(cpus) -> str:
    ranges: list[list[int]] = []
    for c in sorted(cpus):
        if ranges and c == ranges[-1][1] + 1:
            ranges[-1][1] = c
        else:
            ranges.append([c, c])
    return ",".join(str(a) if a == b else f"{a}-{b}" for a, b in ranges)


# ── FPS Monitoring ──────────────────────────────────────────────────────


def walk_dumps(log_lines):
    """Yield (dump, line) for each line inside a stat dump.

    *dump* is the timestamp of the dump's start banner.  The line's own timestamp is
    not used, because one dump can take more than one second to print.  Lines
    outside the banners are skipped, for example the last stats that a session
    prints when it is freed.
    """
    dump = None
    for line in log_lines:
        if DUMP_START in line:
            # A banner without a timestamp (another log format) starts no dump.
            ts = _TS_RE.search(line)
            dump = ts.group(1) if ts else None
        elif DUMP_END in line:
            dump = None
        if dump:
            yield dump, line


def _fps_dumps(log_lines, session_pattern):
    """Parse per-session FPS stat lines → {dump: {session_id: fps}}, in log order."""
    fps_re = re.compile(session_pattern)
    dumps = {}
    for dump, line in walk_dumps(log_lines):
        m = fps_re.search(line)
        if m:
            dumps.setdefault(dump, {})[int(m.group(2))] = float(m.group(3))
    return dumps


def _steady_window(dumps, num_sessions):
    """Pick the stat dumps that cover steady-state traffic → (list, reason).

    MTL emits one stat line per session per dump, so a dump is a census of
    the sessions alive at that moment and the FPS it reports is the average
    over the period since the previous dump.  Two kinds of dump therefore
    cannot be compared against the target rate:

    * **Partial-period dumps.**  Session create and session free happen
      *inside* a dump period, so the first dump naming every session covers
      the last session's ramp-up and the last one covers the first free.  A
      1 s slice of a 10 s period reads as 6 fps at full rate.
    * **Pre-traffic dumps.**  RX sessions exist and report 0 fps from
      creation until the sender starts, which on the RX side is a separate
      process on another host.

    So: bound the window by the first and last dump naming every session,
    take what lies strictly between them, and start after the first dump in
    which every session is live.  Everything from there on is retained
    *including* zeros — a mid-run collapse is the failure this metric exists
    to catch, not an artifact.

    Dumps inside the bounds that name only some sessions are kept: no
    session can be created or freed there, so a short census is a stat line
    lost in transport, and the sessions it does name still reported a whole
    period.
    """
    stamps = list(dumps)
    full = [i for i, ts in enumerate(stamps) if len(dumps[ts]) == num_sessions]
    if len(full) < 2 or full[-1] - full[0] < 2:
        return [], f"no run of dumps naming all {num_sessions} sessions"
    window = stamps[full[0] + 1 : full[-1]]
    live = next(
        (
            i
            for i, ts in enumerate(window)
            if len(dumps[ts]) == num_sessions and all(v > 0 for v in dumps[ts].values())
        ),
        None,
    )
    if live is None:
        return [], "no dump had every session live"
    return window[live + 1 :], ""


def _monitor_fps_generic(
    log_lines,
    expected_fps,
    num_sessions,
    session_pattern,
    fps_tolerance_pct=FPS_TOLERANCE_PCT,
    max_drop_pct=0.0,
    sent=None,
):
    """Parse log lines, judge the steady window, return (all_ok, count, details).

    The window comes from :func:`_steady_window`; a run whose window holds
    fewer than ``FPS_MIN_STEADY_SAMPLES`` dumps is reported as a failure
    rather than judged on what little is left, since too few samples is
    exactly the state in which one partial dump decides the verdict.

    When *max_drop_pct* > 0, a **trimmed mean** is used: the worst
    ``max_drop_pct`` fraction of per-session FPS samples are discarded
    before computing the average.  This makes the metric resilient to
    short transient NIC/system events that briefly drop all sessions
    to zero without indicating a real capacity problem.

    *sent* is what :func:`sent_at_rate` returns for the receiver's sender.  A
    receiver cannot get more frames than its sender sends.  So a receiver session
    below the bar still passes when all of these are true:

    - its sender ramped up to the bar;
    - the receiver session is at the bar in the last dump of its window;
    - its average is at least *fps_tolerance_pct* of the sender's average.
    """
    min_required = expected_fps * fps_tolerance_pct
    dumps = _fps_dumps(log_lines, session_pattern)

    window, reason = _steady_window(dumps, num_sessions)
    if not reason and len(window) < FPS_MIN_STEADY_SAMPLES:
        reason = (
            f"steady window is only {len(window)} dump(s), "
            f"need {FPS_MIN_STEADY_SAMPLES}; raise test_time"
        )
        window = []

    session_fps = {}
    for ts in window:
        for sid, fps_val in dumps[ts].items():
            session_fps.setdefault(sid, []).append(fps_val)

    def _trimmed_mean(hist):
        """Compute mean of *hist*, dropping the worst max_drop_pct fraction."""
        if not hist:
            return 0.0
        if max_drop_pct <= 0 or len(hist) <= 2:
            return sum(hist) / len(hist)
        n_drop = max(1, int(len(hist) * max_drop_pct))
        trimmed = sorted(hist)[n_drop:]  # drop lowest n_drop values
        return sum(trimmed) / len(trimmed) if trimmed else 0.0

    means = {sid: _trimmed_mean(hist) for sid, hist in session_fps.items() if hist}
    ok_sessions = {sid for sid, mean in means.items() if mean >= min_required}
    sent = sent or {}
    ramp = {
        sid
        for sid, mean in means.items()
        if sid not in ok_sessions
        and sid in sent
        and session_fps[sid][-1] >= min_required
        and mean >= fps_tolerance_pct * sent[sid]
    }
    ok_sessions |= ramp
    details = {
        "successful_count": len(ok_sessions),
        "successful_sessions": sorted(ok_sessions),
        "sender_ramp_sessions": sorted(ramp),
        "session_fps_history": session_fps,
        "session_fps_mean": means,
        "min_required_fps": min_required,
        "window": window,
        "window_reject_reason": reason,
    }
    return len(ok_sessions) == num_sessions, len(ok_sessions), details


def dump_fps(log_lines, direction):
    """The rate of each session in each stat dump → {dump: {session_id: fps}}."""
    return _fps_dumps(log_lines, _TX_FPS_RE if direction == "tx" else _RX_FPS_RE)


def sent_at_rate(details):
    """The sender sessions that ramped up to the bar → {sid: mean fps}.

    A session ramped up when its last dump is at the bar, and no dump is more than
    1 % below the dump before it.  A sender that a full link or a busy core holds
    back never gets to the bar.  A sender that slows down on the way fails the
    second condition.
    """
    bar = details["min_required_fps"]
    return {
        sid: details["session_fps_mean"][sid]
        for sid, hist in details["session_fps_history"].items()
        if hist
        and hist[-1] >= bar
        and all(b >= FPS_TOLERANCE_PCT * a for a, b in zip(hist, hist[1:]))
    }


_TX_FPS_RE = r"TX_VIDEO_SESSION\(\d+,(\d+):app_tx_st20p_(\d+)\):\s+fps\s+([\d.]+)"
# Video, audio and ancillary sessions.
_RX_FPS_RE = r"RX_\w+_SESSION\((?:\d+,)?(\d+):app_rx_st\d0p_(\d+)\):\s+fps\s+([\d.]+)"


def monitor_tx_fps(
    log_lines,
    expected_fps,
    num_sessions,
    fps_tolerance_pct=FPS_TOLERANCE_PCT,
    max_drop_pct=0.0,
):
    """Monitor TX FPS from RxTxApp logs."""
    return _monitor_fps_generic(
        log_lines,
        expected_fps,
        num_sessions,
        _TX_FPS_RE,
        fps_tolerance_pct,
        max_drop_pct,
    )


def monitor_rx_fps(
    log_lines,
    expected_fps,
    num_sessions,
    fps_tolerance_pct=FPS_TOLERANCE_PCT,
    max_drop_pct=0.0,
    sent=None,
):
    """Monitor RX FPS from RxTxApp logs."""
    return _monitor_fps_generic(
        log_lines,
        expected_fps,
        num_sessions,
        _RX_FPS_RE,
        fps_tolerance_pct,
        max_drop_pct,
        sent,
    )


def companion_window(log_lines, direction):
    """The stat dumps of steady traffic in a companion's log → list of dumps.

    An RX companion's log is read after its sender stopped, so its last dumps can
    show no live session.  Those dumps are removed first.  The dump in which the
    sender stopped is then the last one, and _steady_window() removes it.

    _steady_window() needs the number of sessions to expect in each dump.  That is
    the most sessions that any dump shows, not the number configured: a session
    whose stat lock is busy misses a dump, and in some runs every dump misses one.
    """
    dumps = _fps_dumps(log_lines, _TX_FPS_RE if direction == "tx" else _RX_FPS_RE)
    order = list(dumps)
    while order and not any(dumps[order[-1]].values()):
        del dumps[order.pop()]
    census = max(map(len, dumps.values()), default=0)
    window, reason = (
        _steady_window(dumps, census) if census else ([], "no session stats")
    )
    if reason:
        logger.warning(f"Companion {direction.upper()}: {reason}, so no rate")
    return window


# ── Frame Count Extraction ──────────────────────────────────────────────


def _extract_max_frames(log_lines, *patterns):
    """Extract max frame count per session from log lines matching any pattern."""
    compiled = [re.compile(p) for p in patterns]
    result = {}
    for line in log_lines:
        for pat in compiled:
            m = pat.search(line)
            if m:
                sid, frames = int(m.group(1)), int(m.group(2))
                if sid not in result or frames > result[sid]:
                    result[sid] = frames
                break
    return result


def monitor_tx_frames(log_lines):
    """Extract TX frame counts per session → {session_id: max_frames}."""
    return _extract_max_frames(
        log_lines,
        r"TX_VIDEO_SESSION\(\d+,\d+:app_tx_st20p_(\d+)\):\s+fps\s+[\d.]+\s+frames\s+(\d+)",
    )


def monitor_rx_frames_simple(log_lines):
    """Extract RX frame counts per session → {session_id: max_frames}."""
    return _extract_max_frames(
        log_lines,
        r"RX_VIDEO_SESSION\(\d+,\d+:app_rx_st20p_(\d+)\):\s+fps\s+[\d.]+\s+frames\s+(\d+)",
        r"app_rx_st20p_result\((\d+)\),\s+OK,\s+fps\s+[\d.]+,\s+(\d+)\s+frame received",
    )


# ── Throughput & Device Rate ────────────────────────────────────────────


def _collect_in_window(log_lines, data_pattern, window):
    """Yield regex matches for data lines of the stat dumps in *window*.

    Each stat line covers the time since the previous dump.  So only the dumps of
    steady traffic are used.  A dump in which a session starts or stops covers only
    part of that time, and a receiver's dumps after its sender stopped show zero.
    """
    compiled = re.compile(data_pattern)
    window = set(window)
    for dump, line in walk_dumps(log_lines):
        m = compiled.search(line) if dump in window else None
        if m:
            yield m


def monitor_tx_throughput(log_lines, window):
    """Monitor TX per-session throughput (Mb/s)."""
    hist = {}
    for m in _collect_in_window(
        log_lines,
        r"TX_VIDEO_SESSION\(\d+,(\d+)\):\s+throughput\s+([\d.]+)\s+Mb/s",
        window,
    ):
        hist.setdefault(int(m.group(1)), []).append(float(m.group(2)))
    return {"session_throughput_history": hist}


def monitor_rx_throughput(log_lines, window):
    """Monitor RX per-session throughput (Mb/s)."""
    hist = {}
    for m in _collect_in_window(
        log_lines,
        r"RX_VIDEO_SESSION\(\d+,(\d+)\):\s+throughput\s+([\d.]+)\s+Mb/s",
        window,
    ):
        hist.setdefault(int(m.group(1)), []).append(float(m.group(2)))
    return {"session_throughput_history": hist}


def monitor_dev_rate(log_lines, window):
    """Monitor DEV average TX/RX rate (Mb/s)."""
    tx_hist, rx_hist = [], []
    for m in _collect_in_window(
        log_lines,
        r"DEV\(\d+\):\s+Avr rate,\s+tx:\s+([\d.]+)\s+Mb/s,\s+rx:\s+([\d.]+)\s+Mb/s",
        window,
    ):
        tx_hist.append(float(m.group(1)))
        rx_hist.append(float(m.group(2)))
    return {"tx_rate_history": tx_hist, "rx_rate_history": rx_hist}


def port_rates(log_lines, window, direction):
    """The mean TX or RX rate of each port in the dumps of *window*, in Mb/s."""
    ports = {}
    for m in _collect_in_window(
        log_lines,
        r"DEV\((\d+)\):\s+Avr rate,\s+tx:\s+([\d.]+)\s+Mb/s,\s+rx:\s+([\d.]+)\s+Mb/s",
        window,
    ):
        rate = float(m.group(2 if direction == "tx" else 3))
        ports.setdefault(int(m.group(1)), []).append(rate)
    return [statistics.mean(rates) for _, rates in sorted(ports.items())]


# ── VRX ─────────────────────────────────────────────────────────────────


# The VRX line of tv_stat_log() (lib/src/st2110/st_tx_video_stats.c).
_VRX_RE = (
    r"TX_VIDEO_SESSION\((\d+),(\d+)\): (\d+) frames may break VRX >= 0, a pkt up to "
    r"([\d.]+)us past its target.*?; (\d+) frames started up to [\d.]+us late"
)


def tx_vrx(log_lines, window):
    """Count what MTL flags against the ST 2110-21 VRX model in the dumps of *window*.

    Returns (frames that may break VRX, frames that started late, sessions with
    flagged frames, the worst µs past the target).

    MTL estimates this from the CPU side, and only on ports with RL pacing.  It
    counts a frame once per port (st_header.h), and a frame that started late only
    as late.  A result of 0 does not prove that the stream is clean: an MTL without
    the check, a port that logs "VRX not judged" and an empty window all give 0.
    """
    frames = late = 0
    sessions, worst = set(), 0.0
    for m in _collect_in_window(log_lines, _VRX_RE, window):
        if int(m.group(3)):
            sessions.add(m.group(1, 2))
        frames += int(m.group(3))
        worst = max(worst, float(m.group(4)))
        late += int(m.group(5))
    return frames, late, len(sessions), worst


# ── Result Display ──────────────────────────────────────────────────────


def display_session_results(
    direction,
    dma_label,
    num_sessions,
    fps,
    fps_details,
    tx_frame_counts,
    rx_frame_counts,
    fps_tolerance_pct=FPS_TOLERANCE_PCT,
    throughput_details=None,
    dev_rate=None,
    companion_throughput_details=None,
    companion_dev_rate=None,
):
    """Display FPS, frame count, and throughput results for all sessions."""
    ok_ids = fps_details.get("successful_sessions", [])
    min_req = fps_details.get("min_required_fps", fps * fps_tolerance_pct)
    window = fps_details.get("window") or []

    logger.info("=" * 80)
    logger.info(
        f"{direction} Results{dma_label}: {len(ok_ids)}/{num_sessions} sessions "
        f"at {fps:.2f} fps (min: {min_req:.2f})"
    )
    if window:
        logger.info(
            f"  Steady window: {len(window)} stat dumps, " f"{window[0]} … {window[-1]}"
        )
    else:
        logger.info(
            "  Steady window: none — "
            f"{fps_details.get('window_reject_reason', 'no FPS data')}"
        )
    ramp = fps_details.get("sender_ramp_sessions")
    if ramp:
        logger.info(
            f"  Passed as receivers of a sender that ramped up to the bar (at the "
            f"bar by the end, and at least {fps_tolerance_pct:.0%} of what was sent): "
            f"{len(ramp)} sessions (S{', S'.join(map(str, ramp))})"
        )
    logger.info("=" * 80)

    for sid in range(num_sessions):
        hist = fps_details.get("session_fps_history", {}).get(sid, [])
        tx_f = tx_frame_counts.get(sid, 0)
        rx_f = rx_frame_counts.get(sid, 0)
        pct = f"{rx_f / tx_f * 100:.1f}%" if tx_f > 0 else "N/A"
        if hist:
            avg = sum(hist) / len(hist)
            status = "✓" if sid in ok_ids else "✗"
            logger.info(
                f"  S{sid}: FPS avg={avg:.1f} min={min(hist):.1f} "
                f"max={max(hist):.1f} {status} | TX={tx_f} RX={rx_f} ({pct})"
            )
        else:
            logger.info(f"  S{sid}: No FPS data ✗ | TX={tx_f} RX={rx_f} ({pct})")

    # Throughput (informational only)
    _log_throughput("Measured", direction, throughput_details, dev_rate, num_sessions)
    comp_dir = "RX" if direction == "TX" else "TX"
    _log_throughput(
        "Companion",
        comp_dir,
        companion_throughput_details,
        companion_dev_rate,
        num_sessions,
    )
    logger.info("=" * 80)


def _log_throughput(label, direction, tp_details, dev_rate, num_sessions):
    """Log throughput summary for one side (measured or companion)."""
    if not tp_details and not dev_rate:
        return
    logger.info(f"  --- {label} ({direction}) throughput [informational] ---")
    if dev_rate:
        for key, name in [("tx_rate_history", "TX"), ("rx_rate_history", "RX")]:
            vals = dev_rate.get(key, [])
            avg = sum(vals) / len(vals) if vals else 0.0
            logger.info(f"    DEV {name}: {avg:.2f} Mb/s ({len(vals)} samples)")
    if tp_details:
        for sid in range(num_sessions):
            vals = tp_details.get("session_throughput_history", {}).get(sid, [])
            if vals:
                logger.info(
                    f"    S{sid} ({direction}): avg={sum(vals)/len(vals):.2f} "
                    f"min={min(vals):.2f} max={max(vals):.2f} Mb/s"
                )


# ── Scheduler Cores ─────────────────────────────────────────────────────


# What sch_get_lcore() logs as it hands an RX session a packet lcore (lib/src/mt_sch.c).
_RXV_LCORE_RE = re.compile(r"sch_get_lcore, succ on \w+ lcore (\d+) for lib_rxv_ring")


def data_cores(log_lines, window, system_sch=None):
    """The cores the sessions ran on → {scheduler or packet lcore: lcore}.

    A scheduler polls its core at 100 % however busy it is.  So the cores a run
    needs are those of the schedulers that carry tasklets in the stat dumps of
    *window*.  Scheduler *system_sch* does not count: with dedicated_sys_lcore,
    scheduler 0 runs only MTL's own tasklets, such as CNI's and PTP's.  An RX session
    over 40 Gb/s without DMA also polls a packet lcore of its own
    (rv_init_pkt_lcore_if_needed()), and those count too.
    """
    cores = {}
    for m in _collect_in_window(
        log_lines, r"SCH\((\d+):[^)]*\): tasklets (\d+), lcore (\d+)", window
    ):
        if int(m.group(2)) and int(m.group(1)) != system_sch:
            cores[int(m.group(1))] = int(m.group(3))
    for line in log_lines:
        if m := _RXV_LCORE_RE.search(line):
            cores[f"rxv {m.group(1)}"] = int(m.group(1))
    return cores


def loop_time(log_lines, window, system_sch=None):
    """The time in ns that the busiest scheduler needed for one pass over its tasklets:
    its median over the stat dumps of *window*, 0 without one.  The more work a session
    is, the longer it takes.  *system_sch* as for data_cores()."""
    loops = {}
    for m in _collect_in_window(log_lines, r"SCH\((\d+):.*avg loop (\d+) ns", window):
        if int(m.group(1)) != system_sch:
            loops.setdefault(m.group(1), []).append(int(m.group(2)))
    return round(max(map(statistics.median, loops.values()), default=0))


# ── The metrics of a run ────────────────────────────────────────────────


# Not a scheduler with no tasklet: the system scheduler of a multi-core case is empty.
_SCH_LOOP_RE = r"SCH\((\d+):.*tasklets [1-9]\d*, .*avg loop (\d+) ns"
_SCH_SESSION_RE = r"[TR]X_VIDEO_SESSION\((\d+),(\d+):"
_CPU_BUSY_RE = r"_VIDEO_SESSION\(.*throughput .*cpu busy ([\d.]+)"
# Only with the option --tasklet_time of RxTxApp, which makes each pass longer: MTL then
# reads the clock around each tasklet and each session.
_TASKLET_RE = r"SCH\(\d+,\d+\): tasklet ([^,]+), avg ([\d.]+)us"


def run_metrics(log_lines, window, direction, system_sch=None, mem_mbps=None):
    """What the measured app needed in the dumps of *window*, as "metrics" of a run in
    performance_results.json has it. A value that was not measured has no key.
    *system_sch* as for data_cores()."""
    loops, sessions, tasklets, fps = {}, {}, {}, {}
    for m in _collect_in_window(log_lines, _SCH_LOOP_RE, window):
        if int(m[1]) != system_sch:
            loops.setdefault(int(m[1]), []).append(int(m[2]))
    for m in _collect_in_window(log_lines, _SCH_SESSION_RE, window):
        sessions.setdefault(int(m[1]), set()).add(int(m[2]))
    for m in _collect_in_window(log_lines, _TASKLET_RE, window):
        tasklets.setdefault(m[1], []).append(1000 * float(m[2]))
    busy = [float(m[1]) for m in _collect_in_window(log_lines, _CPU_BUSY_RE, window)]
    rates = dump_fps(log_lines, direction)
    for dump in filter(rates.get, window):
        for session, rate in rates[dump].items():
            fps.setdefault(session, []).append(rate)
    metrics = {
        "loop_ns": loop_time(log_lines, window, system_sch) or None,
        "cpu_busy": statistics.mean(busy) if busy else None,
        "mem_mbps": mem_mbps,
        "fps_min": min(map(statistics.mean, fps.values()), default=None),
        "tasklets": {name: statistics.mean(v) for name, v in tasklets.items()},
        "schedulers": [
            {
                "id": sch,
                "loop_ns": statistics.mean(v),
                "sessions": len(sessions.get(sch, ())),
            }
            for sch, v in sorted(loops.items())
        ],
    }
    return {name: v for name, v in metrics.items() if v not in (None, {}, [])}
