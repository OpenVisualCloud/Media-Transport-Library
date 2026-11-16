# SPDX-License-Identifier: BSD-3-Clause
# Copyright(c) 2026 Intel Corporation

"""B against A: each metric's change over the paired rounds, its noise and its outcome."""

from __future__ import annotations

import math
import re
import statistics
from dataclasses import dataclass

from .records import LOSS_ROWS, ST22P_BUCKET_NS, TX_REPLAN

# A difference is a change from MIN_CHANGE_PCT and outside the noise, the half width of
# its confidence interval at NOISE_LEVEL, else none. A change is of high or medium
# confidence when it is outside its interval at that level too, else of low.
MIN_CHANGE_PCT = 2.0
NOISE_LEVEL = 0.95
CONFIDENCE = (("high", 0.999), ("medium", 0.99))
# The class and the mark of an outcome in the report.
OUTCOMES = {
    "regression": ("r", "❌"),
    "improvement": ("i", "✅"),
    "differs": ("d", "➖"),
    "unchanged": ("", ""),
    "n/a": ("", ""),
}
CHANGES = ("regression", "improvement", "differs")

# The steps MTL prints a time in, and the bucket of st22p's percentiles, and so the
# least noise of their rows: a difference within one step tells nothing.
PRINT_STEPS = (
    ((" avg loop (ns)", " avg loop, traced (ns)"), 1),
    (" timed (us)", 0.01),
    ((" p50, timed (ms)", " p99, timed (ms)"), ST22P_BUCKET_NS / 1e6),
)

# The tasklet rows that the summary scores outside its verdict: the timed window runs
# slower than production, and a tasklet on several schedulers would count several times.
TASKLET_ROWS = re.compile(r"sch_\d+ .+ (avg|p99), timed \(us\)")
# The st22p stage rows that the summary shows outside its verdict too: the codec's.
CODEC_ROWS = re.compile(r"st22p (encode|decode) (avg|p99), timed \(ms\)")
# The key rows that the summary shows outside its verdict when both builds use one NIC
# and its node's memory: A/A runs read RX memory bandwidth apart, for rounds at a time,
# for a cause not yet known (doc/development/perf_compare.md §3.3).
ONE_NIC_ROWS = {("rx", "memory bandwidth (MB/s)")}
CPU_STAGES = "CPU by stage"
CODEC_STAGES = "st22p stages, timed: each frame's time between two probes"

SAMPLED = "Tasklets, 1 loop in 64 timed"
TIMED = "Tasklet call times, every call timed"
SESSIONS = "Video session call times, every session timed"

# Each row by its pattern, the first that matches: its group, in report order, and its
# flags: "+" better higher, "=" no better direction (doc/development/perf_compare.md
# §4.4), else a cost; "K" a key row of the summary's verdict, "O" one of a role whose
# builds delivered different frame rates, as under overload, where the costs of a second
# grow with the frames. The loss rows, 0 when healthy, are key once a build counts any.
# The worst session is key in every role, but for an RX at its TX's rate: one session
# that starves moves the mean little.
ROWS = tuple(
    (re.compile(pattern), group, flags)
    for pattern, group, flags in (
        (r"fps \(worst session\)", "Delivery", "+KO"),
        (r"fps \(mean of sessions\)", "Delivery", "+O"),
        (rf"(RX|TX) rate(, port \d+)? \(Gb/s\)|{TX_REPLAN} \(/s\)", "Delivery", "="),
        ("|".join(LOSS_ROWS), "Delivery", ""),
        (r"scheduler threads per frame \(ms\)", CPU_STAGES, "KO"),
        (r"scheduler threads \(CPUs\)|\w+ threads per frame \(ms\)", CPU_STAGES, ""),
        (r"\w+ threads (\(CPUs\)|utilization \(%\))", CPU_STAGES, "="),
        (r"st22p encode to send \w+, timed \(ms\)", CODEC_STAGES, "="),
        (r"st22p .+ \w+, timed \(ms\)", CODEC_STAGES, ""),
        (r"sch_\d+ avg loop \(ns\)", "Scheduler loops", "K"),
        (r"video cpu busy \(%\)", "CPU", "K"),
        (r"sch preemptions \(/s\)", "CPU", ""),
        (r"IPC|core clock \(GHz\)", "CPU", "="),
        (r"memory bandwidth \(MB/s\)|LLC misses \(M/s\)", "Memory and cache", "K"),
        (r"LLC .+", "Memory and cache", "="),
        (r"RX work \(ns/pkt\)", SAMPLED, "KO"),
        (r"sch_\d+ avg loop, traced \(ns\)|.+ \((ns/call|% of a core)\)", SAMPLED, ""),
        (r"sch_\d+ .+ \w+, timed \(us\)", TIMED, ""),
        (r"sch_\d+ .+ \w+, session timed \(us\)", SESSIONS, ""),
    )
)
GROUPS = tuple(dict.fromkeys(group for _, group, _ in ROWS))
RE_TIMED_ROW = re.compile(r"sch_(\d+) (.+) (\w+), (?:session )?timed \(us\)")


@dataclass
class Row:
    metric: str
    a: float | None
    b: float | None
    diff: float | None  # the change of B from A in % of A, as scored
    noise: float | None  # the half width of its interval at NOISE_LEVEL, in % too
    rounds: tuple = ()  # (B - A) in % of A's mean, of each round that has both, A not 0
    df: int = 0  # the degrees of freedom of the noise


def _central(t: float, df: int) -> float:
    """P(|T| < t) of Student's t with *df* degrees of freedom (Abramowitz and Stegun
    26.7.3 and 26.7.4)."""
    theta = math.atan(abs(t) / math.sqrt(df))
    cos2, total = math.cos(theta) ** 2, 0.0
    term = math.cos(theta) if df % 2 else 1.0
    for k in range(df % 2, df - 1, 2):
        total += term
        term *= cos2 * (k + 1) / (k + 2)
    if df % 2 == 0:
        return math.sin(theta) * total
    return 2 / math.pi * (theta + math.sin(theta) * total)


def _paired(diffs: list[float], slot1: list[bool]) -> tuple[float, float | None, int]:
    """The change of B from A of its rounds' differences *diffs*, each with whether B
    was in slot 1: the mean of the means of the rounds with B in either slot, so a
    slot effect drops out; the half width of its interval at NOISE_LEVEL, by Student's
    t from the spread of the rounds about their slot's mean; and its degrees of
    freedom. Without a round with B in each slot and one more, the noise is None and
    the change the mean of *diffs*."""
    groups = [[d for d, s in zip(diffs, slot1) if s is side] for side in (False, True)]
    df = len(diffs) - 2
    if not all(groups) or df < 1:
        return statistics.mean(diffs), None, 0
    means = [statistics.mean(g) for g in groups]
    spread = sum((d - m) ** 2 for g, m in zip(groups, means) for d in g) / df
    se = math.sqrt(spread * sum(1 / len(g) for g in groups)) / 2
    return sum(means) / 2, Scoring.t_quantile(NOISE_LEVEL, df) * se, df


def _mean(values):
    values = [v for v in values if v is not None]
    return statistics.mean(values) if values else None


class Scoring:
    """The rows of B against A: each one's paired change, noise, outcome and confidence."""

    @staticmethod
    def t_quantile(level: float, df: int) -> float:
        """The t of Student's t with *df* degrees of freedom whose interval -t to t
        holds *level* of it, by bisection."""
        low, high = 0.0, 1.0
        while _central(high, df) < level:
            low, high = high, 2 * high
        for _ in range(60):
            mid = (low + high) / 2
            low, high = (mid, high) if _central(mid, df) < level else (low, mid)
        return high

    @staticmethod
    def compare(rounds: list[dict], side: str) -> list[Row]:
        """Rows of one side of *rounds*, each with its "metrics", {"A": {side: metrics},
        "B": {side: metrics}}, and its "order", the label in each slot.

        A row is scored over the rounds in which both builds have it, each round's
        difference B - A taken within the round, in % of A's mean over them, so that
        what the round shares cancels: _paired() of those. Its means are of those rounds
        too, or of each build's own without one.
        """
        names = dict.fromkeys(
            n for r in rounds for x in "AB" for n in r["metrics"][x].get(side, {})
        )
        rows = []
        for name in names:
            values = [
                [r["metrics"][x].get(side, {}).get(name) for x in "AB"] for r in rounds
            ]
            pairs = [(v, r["order"][1] == "B") for v, r in zip(values, rounds)]
            pairs = [(v, slot1) for v, slot1 in pairs if None not in v]
            if pairs:
                a, b = (statistics.mean(v[i] for v, _ in pairs) for i in (0, 1))
            else:
                a, b = (_mean(v[i] for v in values) for i in (0, 1))
            # A at 0 has no (B - A) / A: Scoring.change() scores B's mirror
            ref = a or b
            diffs = tuple(100 * (y - x) / ref for (x, y), _ in pairs) if ref else ()
            diff = noise = None
            df = 0
            if diffs:
                diff, noise, df = _paired(list(diffs), [slot1 for _, slot1 in pairs])
            elif a and b is not None:
                diff = 100 * (b - a) / a
            step = next((s for end, s in PRINT_STEPS if name.endswith(end)), 0)
            # no less than a step, in % of ref as the change, past the float rounding of
            # b - a
            if noise is not None and step:
                noise = max(noise, 100 * step * (1 + 1e-9) / abs(ref))
            shown = diffs if a else ()
            rows.append(Row(name, a, b, diff if a else None, noise, shown, df))
        return rows

    @staticmethod
    def no_change(diff: float, noise: float | None) -> bool:
        """Whether *diff* is no change: under MIN_CHANGE_PCT or within its *noise*."""
        return abs(diff) < MIN_CHANGE_PCT or (noise is not None and abs(diff) <= noise)

    @staticmethod
    def change(r: Row) -> float:
        """The difference of *r* as scored: A at 0 has no (B - A) / A, so B above it is
        the mirror of B at 0, -100%."""
        return r.diff if r.a else 100.0

    @staticmethod
    def outcome(r: Row) -> str:
        """How the candidate did in *r*: a regression or an improvement, lower for a
        cost and higher for a row flagged "+" in ROWS; "differs" for a change of a row
        with no better direction; "unchanged" for no change; "n/a" without a value, or
        without a noise estimate, as of under 3 valid rounds or of rounds with B in one
        slot only, for values that differ by MIN_CHANGE_PCT or more.
        """
        if None in (r.a, r.b):
            return "n/a"
        if r.noise is None:
            small = r.diff is not None and abs(r.diff) < MIN_CHANGE_PCT
            return "unchanged" if r.a == r.b or small else "n/a"
        if Scoring.no_change(Scoring.change(r), r.noise):
            return "unchanged"
        flags = Scoring.group(r.metric)[2]
        if "=" in flags:
            return "differs"
        return (
            "improvement" if (Scoring.change(r) > 0) == ("+" in flags) else "regression"
        )

    @staticmethod
    def confidence(r: Row) -> str:
        """How sure a change of *r* is: high or medium when it is outside its interval
        at that level of CONFIDENCE too, low else; "" for no change."""
        if Scoring.outcome(r) not in CHANGES:
            return ""
        if not r.noise:  # every round differed alike
            return CONFIDENCE[0][0]
        t = abs(Scoring.change(r)) / r.noise * Scoring.t_quantile(NOISE_LEVEL, r.df)
        return next(
            (name for name, level in CONFIDENCE if t > Scoring.t_quantile(level, r.df)),
            "low",
        )

    @staticmethod
    def build_names(labels: dict) -> dict:
        """The builds as the report names them; equal labels, as of an A/A run, with
        their roles."""
        if labels["A"] != labels["B"]:
            return dict(labels)
        return {"A": f"{labels['A']} (baseline)", "B": f"{labels['B']} (candidate)"}

    @staticmethod
    def group(metric: str) -> tuple[int, str, str]:
        """The order, the title and the flags of the group of *metric*, of ROWS."""
        for pattern, group, flags in ROWS:
            if pattern.fullmatch(metric):
                return GROUPS.index(group), group, flags
        return len(GROUPS), "Other", ""

    @staticmethod
    def is_key_row(r: Row, overloaded: bool = False) -> bool:
        """Whether the summary's verdict scores *r*: a loss row once a build counted
        any, or a key row that both builds have, flagged "K" in ROWS, or "O" for an
        *overloaded* role, one whose builds delivered different frame rates."""
        if r.metric in LOSS_ROWS:
            return bool(r.a or r.b)
        key = "O" if overloaded else "K"
        return key in Scoring.group(r.metric)[2] and None not in (r.a, r.b)
