# SPDX-License-Identifier: BSD-3-Clause
# Copyright(c) 2026 Intel Corporation

"""Two MTL builds, A and B, in turn on the SUT with the same load, and what B changes."""

import json
import math
import os
import re
import statistics
from dataclasses import dataclass, field

from .const import PERF_LOG_FOLDER
from .execute import run, sh
from .performance_monitoring import monitor_rx_fps, monitor_tx_fps, walk_dumps

# What a build has in its directory and in .local_install.
PARTS = ("dpdk", "mtl")

# Each value of a stat dump, and the metric that it counts for.
_METRICS = (
    ("scheduler {} loop (ns)", re.compile(r"SCH\((\d+):.*avg loop (\d+) ns")),
    (
        "session CPU busy (%)",
        re.compile(r"_VIDEO_SESSION\(.*throughput .*cpu busy ([\d.]+)"),
    ),
    (
        "{} average (us)",
        re.compile(r"SCH\(\d+,\d+\): tasklet ([^,]+), avg ([\d.]+)us"),
    ),
)
# A change below this, in percent, is no difference.
MIN_CHANGE = 2.0
# Student's t, 95 % two-sided, by the degrees of freedom.
_T95 = (12.71, 4.30, 3.18, 2.78, 2.57, 2.45, 2.36)


def metrics(lines: list[str], direction: str, fps: float, sessions: int) -> dict:
    """{metric: mean} over the steady stat dumps of a run of the measured app."""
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
    return result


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


def rows(runs: list[dict]) -> list[dict]:
    """The result of each metric that every run of the whole rounds has."""
    pairs = whole_rounds(runs)
    result = []
    for name in pairs[0][0] if pairs else ():
        if not all(a.get(name) and b.get(name) for a, b in pairs):
            continue  # one build does not print it, or 0
        a, b = ([pair[i][name] for pair in pairs] for i in (0, 1))
        diff, noise = change(a, b)
        verdict = "same"
        if abs(diff) >= MIN_CHANGE and noise is not None and abs(diff) > noise:
            higher_is_better = name.startswith("frame rate")
            verdict = "better" if (diff > 0) == higher_is_better else "worse"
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


def compliance_result(compliance: dict) -> str:
    """What B changes in the ST 2110-21 compliance: *compliance* has the verdict on each
    build, or nothing."""
    if not compliance:
        return ""
    if not all(c.get("judged") for c in compliance.values()):
        return "not judged"
    a, b = (compliance[x]["narrow"] == compliance[x]["streams"] for x in "AB")
    if a == b:
        return "same" if a else "both fail"
    return "better" if b else "worse"


@dataclass
class Comparison:
    """Rounds of one run of build A and one of build B; each second round starts
    with B."""

    dirs: dict[str, str]  # "A" or "B": the directory of the build on the SUT
    names: dict[str, str]
    rounds: int
    lines: list[str] = field(default_factory=list)  # the output of the last run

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

    def runner(self, *args, **kwargs):
        """execute.run() that keeps the output, for metrics()."""
        result = run(*args, **kwargs)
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

    def execute(self, host, mtl_path, case, load, run_once, judge=None) -> str:
        """Call *run_once(phase)* for each run and save the result of *case* for
        compare_report.py; *host* is the SUT. *load* has title, direction, fps and
        sessions. *judge(build)*, if given, returns the EBU LIST verdict on the streams
        that a build sends. Returns why there is no result, or ""."""
        runs = []
        compliance = {}
        try:
            for n in range(self.rounds):
                for build in "AB" if n % 2 == 0 else "BA":
                    self._use(host, mtl_path, build)
                    self.lines = []
                    passed = run_once(f"ROUND {n + 1} BUILD {build}")
                    values = {}
                    if passed:
                        values = metrics(
                            self.lines, load["direction"], load["fps"], load["sessions"]
                        )
                    runs.append(
                        dict(round=n + 1, build=build, passed=passed, metrics=values)
                    )
            for build in "AB" if judge else "":
                self._use(host, mtl_path, build)
                try:
                    compliance[build] = judge(build)
                except Exception as e:
                    compliance[build] = {"text": f"not judged: {type(e).__name__}: {e}"}
        finally:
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
                        "rows": rows(runs),
                        "compliance": compliance,
                        "compliance_result": compliance_result(compliance),
                    },
                    f,
                    indent=1,
                )
        kept = len(whole_rounds(runs))
        if kept < 2:
            return f"only {kept} of {self.rounds} rounds have a result"
        return ""
