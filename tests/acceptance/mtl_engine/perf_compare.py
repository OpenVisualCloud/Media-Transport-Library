# SPDX-License-Identifier: BSD-3-Clause
# Copyright(c) 2026 Intel Corporation

"""Two MTL builds, A and B, in turn on the SUT with the same load, and what B changes."""

import logging
import math
import re
import statistics
from dataclasses import dataclass, field

from .execute import run, sh
from .performance_monitoring import monitor_rx_fps, monitor_tx_fps, walk_dumps

logger = logging.getLogger(__name__)

# What a build has in its directory and in .local_install.
PARTS = ("dpdk", "mtl")
REPORT = "logs/performance/compare.md"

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


def change(a: list[float], b: list[float]) -> tuple[float, float]:
    """The mean change from *a* to *b* over their pairs, and its 95 % noise, both in
    percent of *a*."""
    pairs = [100 * (y - x) / x for x, y in zip(a, b)]
    if len(pairs) < 2:
        return pairs[0], math.inf
    t = _T95[min(len(pairs) - 1, len(_T95)) - 1]
    return (
        statistics.mean(pairs),
        t * statistics.stdev(pairs) / math.sqrt(len(pairs)),
    )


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

    def execute(self, host, mtl_path, title, direction, fps, sessions, run_once):
        """Call *run_once(phase)* for each run and report; *host* is the SUT. Returns
        why there is no result, or ""."""
        kept: dict[str, list[dict]] = {"A": [], "B": []}
        failed = []
        try:
            for n in range(self.rounds):
                pair = {}
                for build in "AB" if n % 2 == 0 else "BA":
                    self._use(host, mtl_path, build)
                    self.lines = []
                    if run_once(f"ROUND {n + 1} BUILD {build}"):
                        pair[build] = metrics(self.lines, direction, fps, sessions)
                    else:
                        failed.append(build)
                if len(pair) == 2:
                    for build, values in pair.items():
                        kept[build].append(values)
        finally:
            self._use(host, mtl_path, None)
        table = self.table(title, kept, failed)
        logger.info(f"\n{table}")
        with open(REPORT, "a") as f:
            f.write(table + "\n")
        if len(kept["A"]) < 2:
            return f"only {len(kept['A'])} of {self.rounds} rounds have a result"
        return ""

    def table(self, title: str, kept: dict, failed: list[str]) -> str:
        """The Markdown table of a case."""
        rows = [
            f"### {title}",
            "",
            f"A: {self.names['A']}, B: {self.names['B']}. "
            f"{len(kept['A'])} of {self.rounds} rounds have a result.",
            *(
                f"Build {x} did not carry the load in {failed.count(x)} runs."
                for x in "AB"
                if x in failed
            ),
            "",
            "| Metric | A | B | Change | Noise | Result |",
            "| --- | ---: | ---: | ---: | ---: | --- |",
        ]
        runs = kept["A"] + kept["B"]
        for name in runs[0] if runs else ():
            if not all(r.get(name) for r in runs):
                continue  # a metric that one build does not print, or 0
            a, b = ([r[name] for r in kept[x]] for x in "AB")
            diff, noise = change(a, b)
            better = diff > 0 if "frame rate" in name else diff < 0
            result = "same"
            if abs(diff) >= MIN_CHANGE and abs(diff) > noise:
                result = "**better**" if better else "**worse**"
            rows.append(
                f"| {name} | {statistics.mean(a):.2f} | {statistics.mean(b):.2f} | "
                f"{diff:+.1f} % | ± {noise:.1f} % | {result} |"
            )
        return "\n".join(rows) + "\n"
