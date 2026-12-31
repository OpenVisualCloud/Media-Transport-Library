# SPDX-License-Identifier: BSD-3-Clause
# Copyright(c) 2026 Intel Corporation

"""Two MTL builds, A and B, in turn on the SUT with the same load, and what B changes."""

import json
import math
import os
import re
import shlex
import statistics
from dataclasses import dataclass, field
from datetime import datetime

from .const import PERF_LOG_FOLDER
from .execute import run, sh
from .perf_ramp import LINE_RATE
from .performance_monitoring import monitor_rx_fps, monitor_tx_fps, walk_dumps

# What a build has in its directory and in .local_install.
PARTS = ("dpdk", "mtl")

# Each value of a stat dump, and the metric that it counts for.
_METRICS = (
    # Not the system scheduler of a multi-core case, which is empty.
    (
        "scheduler {} loop (ns)",
        re.compile(r"SCH\((\d+):.*tasklets [1-9]\d*, .*avg loop (\d+) ns"),
    ),
    (
        "session CPU busy (MTL score)",
        re.compile(r"_VIDEO_SESSION\(.*throughput .*cpu busy ([\d.]+)"),
    ),
    (
        "{} average (us)",
        re.compile(r"SCH\(\d+,\d+\): tasklet ([^,]+), avg ([\d.]+)us"),
    ),
)
# A monitor group of the kernel (resctrl), which the host makes for the account of the
# tests: it counts the memory traffic of the CPUs for the tasks in it.
GROUP = "/sys/fs/resctrl/mon_groups/mtl_perf"
COUNTERS = f"{GROUP}/mon_data/mon_L3_*/mbm_total_bytes"
BANDWIDTH = "CPU memory bandwidth (MB/s)"
# One for each account: the shell of the host expands them.
SAMPLES = "/tmp/mtl_compare_bandwidth_$(id -un)"
SAMPLE_S = 5
PID = "/tmp/mtl_compare_watch_$(id -un).pid"
# Samples the counters, and moves each thread of the app that can run on more than one
# CPU to {cpus}: MTL before 26.09 lets the threads of the application run on the CPU of
# a scheduler. A process of its own: mfd finds the app by its command line.
WATCH = """while sleep {period}; do
echo $(date '+%F %T') $(cat {counters})
for t in $(grep -l 'Cpus_allowed_list:.*[-,]' /proc/$(pgrep -nx 'RxTxApp.*')/task/*/status); do
t=${{t%/status}}; taskset -pc {cpus} ${{t##*/}} >&2; done
done"""
STOP = f"[ ! -O {PID} ] || kill $(cat {PID}); rm -f {PID}"
LOAD = "rounds that carried the load"
MOST = "most sessions in flight"
# Two runs of one build can differ by this many sessions.
MOST_NOISE = 1
# A change below this, in percent, is no difference.
MIN_CHANGE = 2.0
# Nor is one between two bandwidths below this, in MB/s: with DMA the CPUs move nothing.
MIN_BANDWIDTH = 100.0
# Student's t, 95 % two-sided, by the degrees of freedom.
_T95 = (12.71, 4.30, 3.18, 2.78, 2.57, 2.45, 2.36)


def metrics(
    lines: list[str], direction: str, fps: float, sessions: int, samples: str = ""
) -> dict:
    """{metric: mean} over the steady stat dumps of a run of the measured app, with the
    memory bandwidth from *samples*."""
    monitor = monitor_tx_fps if direction == "tx" else monitor_rx_fps
    details = monitor(lines, fps, sessions)[2]
    values: dict[str, list[float]] = {}
    for dump, line in walk_dumps(lines):
        if dump not in details["window"]:
            continue
        for name, pattern in _METRICS:
            if m := pattern.search(line):
                *label, value = m.groups()
                values.setdefault(name.format(*label), []).append(float(value))
    result = {name: statistics.mean(v) for name, v in values.items()}
    if means := details["session_fps_mean"]:
        result["frame rate, worst session (fps)"] = min(means.values())
    if details["window"] and (mbs := bandwidth(samples, details["window"])):
        result[BANDWIDTH] = mbs
    return result


def bandwidth(samples: str, window: list[str]) -> float | None:
    """The MB/s that the group moved in the steady dumps *window*, from the lines "date
    time bytes..." of WATCH, or None."""
    points = []
    for line in samples.splitlines():
        day, clock, *counts = line.split()
        if counts and window[0] <= f"{day} {clock}" <= window[-1]:
            if not all(c.isdigit() for c in counts):
                return None  # "Unavailable" or "Error"
            points.append((f"{day} {clock}", sum(map(int, counts))))
    if len(points) < 2:
        return None
    start, end = (datetime.fromisoformat(points[i][0]) for i in (0, -1))
    moved = points[-1][1] - points[0][1]
    return moved / (end - start).total_seconds() / 1e6 or None


def change(a: list[float], b: list[float]) -> tuple[float, float | None]:
    """The mean change from *a* to *b* over their pairs, and its 95 % noise, both in
    percent of *a*. One pair has no noise."""
    pairs = [100 * (y - x) / x for x, y in zip(a, b)]
    if len(pairs) < 2:
        return pairs[0], None
    t = _T95[min(len(pairs) - 1, len(_T95)) - 1]
    return (
        statistics.mean(pairs),
        t * statistics.stdev(pairs) / math.sqrt(len(pairs)),
    )


def whole_rounds(runs: list[dict]) -> list[tuple[dict, dict]]:
    """The metrics (of A, of B) of each round in which both builds carried the load."""
    passed = {(r["round"], r["build"]): r["metrics"] for r in runs if r["passed"]}
    return [
        (values, passed[n, "B"])
        for (n, build), values in sorted(passed.items())
        if build == "A" and (n, "B") in passed
    ]


def load_row(runs: list[dict]) -> dict:
    """The rounds in which each build carried the load, without those that neither
    build decided. A count has no noise."""
    lost = {r["round"] for r in runs if r["passed"] is None}
    judged = [r for r in runs if r["round"] not in lost]
    a, b = (sum(r["passed"] for r in judged if r["build"] == x) for x in "AB")
    if not judged:
        verdict = "not judged"
    elif a != b:
        verdict = "better" if b > a else "worse"
    else:
        verdict = "same" if a + b == len(judged) else "not clear"
    return dict(
        metric=LOAD,
        a=a,
        b=b,
        change=100 * (b - a) / a if a else None,
        noise=None,
        result=verdict,
    )


def rows(runs: list[dict]) -> list[dict]:
    """The result of the load, and of each metric that every run of the whole rounds
    has."""
    pairs = whole_rounds(runs)
    result = [load_row(runs)]
    for name in pairs[0][0] if pairs else ():
        if not all(a.get(name) and b.get(name) for a, b in pairs):
            continue  # one build does not print it, or 0
        a, b = ([pair[i][name] for pair in pairs] for i in (0, 1))
        diff, noise = change(a, b)
        if noise is None:
            verdict = "not judged"
        elif name == BANDWIDTH and max(a + b) < MIN_BANDWIDTH:
            verdict = "same"
        elif abs(diff) > max(noise, MIN_CHANGE):
            higher_is_better = name.startswith("frame rate")
            verdict = "better" if (diff > 0) == higher_is_better else "worse"
        else:
            verdict = "same" if noise <= MIN_CHANGE else "not clear"
        result.append(
            dict(
                metric=name,
                a=statistics.mean(a),
                b=statistics.mean(b),
                change=diff,
                noise=noise,
                result=verdict,
            )
        )
    return result


def most_row(most: dict) -> list[dict]:
    """The row of the most sessions that each build carried, or no row. *most* has the
    result of perf_ramp.run_ramp() of each build. A build that something else than MTL
    stopped carries at least its sessions, so the build with fewer sessions decides."""
    if not most:
        return []
    a, b = (most[x]["sessions"] for x in "AB")
    low, high = sorted(most.values(), key=lambda r: r["sessions"])
    if not high["sessions"]:
        verdict = "not judged"
    elif abs(b - a) <= MOST_NOISE:
        known = all(r["limit"] in ("MTL", LINE_RATE) for r in most.values())
        verdict = "same" if known else "not judged"
    elif low["limit"] != "MTL":
        verdict = "not judged"
    else:
        verdict = "better" if b > a else "worse"
    return [
        dict(
            metric=MOST,
            a=a,
            b=b,
            change=100 * (b - a) / a if a and b else None,
            noise=None,
            result=verdict,
            below={x: r["below"] for x, r in most.items() if "below" in r},
        )
    ]


def compliance_result(compliance: dict) -> str:
    """What B changes in the ST 2110-21 compliance: *compliance* has the verdict on each
    build, or nothing."""
    if not compliance:
        return ""
    if not all(c.get("judged") for c in compliance.values()):
        return "not judged"
    a, b = (compliance[x]["narrow"] == compliance[x]["streams"] for x in "AB")
    if not a and not b:
        return "both fail ({}/{} and {}/{} streams narrow)".format(
            *(compliance[x][key] for x in "AB" for key in ("narrow", "streams"))
        )
    if a == b:
        return "same"
    return "better" if b else "worse"


@dataclass
class Comparison:
    """Rounds of one run of build A and one of build B; each second round starts
    with B."""

    dirs: dict[str, str]  # "A" or "B": the directory of the build on the SUT
    names: dict[str, str]
    rounds: int
    lines: list[str] = field(default_factory=list)  # the output of the last run
    prefix: str = ""  # what the shell of the app runs before the app

    @classmethod
    def of(cls, config) -> "Comparison | None":
        builds = config.getoption("--compare_builds")
        if not builds:
            return None
        names = config.getoption("--compare_names").split(",")
        return cls(
            dict(zip("AB", builds.split(","))),
            dict(zip("AB", names)),
            config.getoption("--compare_rounds"),
        )

    def runner(self, command, **kwargs):
        """execute.run() that keeps the output and counts the bandwidth, for
        metrics()."""
        result = run(self.prefix + command, **kwargs)
        self.lines = (result.stdout_text or "").splitlines()
        return result

    def _use(self, host, mtl_path: str, build: str | None) -> None:
        """Link *build* at .local_install, or put the trees of the job back."""
        for part in PARTS:
            tree = f"{mtl_path}/.local_install/{part}"
            sh(
                host,
                f"[ -L {tree} ] || mv {tree} {tree}.job; rm -f {tree}; "
                + (
                    f"ln -s {self.dirs[build]}/{part} {tree}"
                    if build
                    else f"mv {tree}.job {tree}"
                ),
            )

    def execute(
        self, host, mtl_path, case, load, run_once, judge=None, ramp=None
    ) -> str:
        """Call *run_once(phase)* for each run and save the result of *case* for
        compare_report.py. It returns whether the run carried the load, or None when
        the network or a host decided each attempt. *host* is the SUT. *load* has title,
        direction, fps, sessions and app_cpus, the CPUs for the threads of the
        application. *judge(build)*, if given, returns the EBU LIST verdict on the
        streams that a build sends. *ramp(build)*, if given, returns the most sessions
        that it carries. Returns why there is no result, or ""."""
        runs = []
        most, first_pair, most_rows = {}, {}, []
        compliance = {}
        notes = []
        watch = WATCH.format(counters=COUNTERS, cpus=load["app_cpus"], period=SAMPLE_S)
        sh(
            host,
            f"{STOP}; setsid timeout 5h bash -c {shlex.quote(watch)} "
            f"</dev/null >{SAMPLES} 2>/dev/null & echo $! > {PID}",
        )
        counts_bandwidth = "ok" in sh(
            host, f"[ -w {GROUP}/tasks ] && cat {COUNTERS} && echo ok", check=False
        )
        if counts_bandwidth:
            self.prefix = f"echo $$ > {GROUP}/tasks; "
        else:
            notes.append(
                f"No memory bandwidth: the account of the tests cannot use {GROUP} "
                f"on {host.name} (doc/development/ci_runner_setup.md)."
            )
        try:
            # The first run of a case can be about 10 % faster than all later ones.
            self._use(host, mtl_path, "A")
            run_once("NOT COUNTED, BUILD A")
            for n in range(self.rounds):
                for build in "AB" if n % 2 == 0 else "BA":
                    self._use(host, mtl_path, build)
                    self.lines = []
                    passed = run_once(f"ROUND {n + 1} BUILD {build}")
                    values = {}
                    if passed:
                        values = metrics(
                            self.lines,
                            load["direction"],
                            load["fps"],
                            load["sessions"],
                            sh(host, f"cat {SAMPLES}", check=False),
                        )
                        if counts_bandwidth and BANDWIDTH not in values:
                            notes.append(
                                f"Round {n + 1}, build {build}: the counters gave no "
                                "memory bandwidth."
                            )
                    if passed is None:
                        notes.append(
                            f"Round {n + 1}, build {build}: the network or a host "
                            "decided each attempt, so the round does not count."
                        )
                    runs.append(
                        dict(round=n + 1, build=build, passed=passed, metrics=values)
                    )
                if all(r["passed"] is False for r in runs):
                    judge = ramp = None
                    break  # neither build works, so the next rounds do not either
            for build in "AB" if judge else "":
                self._use(host, mtl_path, build)
                try:
                    compliance[build] = judge(build)
                except Exception as e:
                    compliance[build] = {"text": f"not judged: {type(e).__name__}: {e}"}
            # One measurement can be wrong: a difference needs a second pair that agrees.
            for build in "ABBA" if ramp else "":
                if len(most) == 2 and not first_pair:
                    first_pair = dict(most)
                    if most_row(most)[0]["result"] not in ("better", "worse"):
                        break
                self._use(host, mtl_path, build)
                try:
                    most[build] = ramp(build)
                except Exception as e:
                    most[build] = {"sessions": 0, "limit": f"{type(e).__name__}: {e}"}
                count = most[build]["sessions"] or "no"
                if "below" in most[build]:
                    count = f"fewer than {most[build]['below']}"
                notes.append(
                    f"Build {build} in flight: {count} sessions, "
                    f"limit: {most[build]['limit']}."
                )
            most_rows = most_row(most) if len(most) == 2 else []
            if most_rows and first_pair:
                if most_rows[0]["result"] != most_row(first_pair)[0]["result"]:
                    most_rows[0]["result"] = "not clear"
        finally:
            sh(host, STOP, check=False)
            self._use(host, mtl_path, None)
            folder = os.path.join(
                os.environ.get("MTL_LOG_FOLDER", PERF_LOG_FOLDER), "latest", "compare"
            )
            os.makedirs(folder, exist_ok=True)
            with open(f"{folder}/{case}.json", "w") as f:
                json.dump(
                    {
                        **load,
                        "names": self.names,
                        "runs": runs,
                        "rows": rows(runs) + most_rows,
                        "most": most,
                        "notes": notes,
                        "compliance": compliance,
                        "compliance_result": compliance_result(compliance),
                    },
                    f,
                    indent=1,
                )
        kept = len(whole_rounds(runs))
        if kept < 2 and load_row(runs)["result"] not in ("better", "worse"):
            return f"only {kept} of {self.rounds} rounds have a result"
        return ""
