# SPDX-License-Identifier: BSD-3-Clause
# Copyright(c) 2026 Intel Corporation

"""perf_compare.html and its summary: the rows of each side, the verdict and the rounds."""

from __future__ import annotations

import html
import json
import math
import re
from collections import Counter
from datetime import datetime

from common.generate_report import html_head, platform_html
from mtl_engine.performance_monitoring import FPS_TOLERANCE_PCT
from mtl_engine.wire_compliance import CAPTURE_S, compliant

from .records import CALL_STATS, LOSS_ROWS, MEAN_FPS
from .scoring import (
    CHANGES,
    CODEC_ROWS,
    CONFIDENCE,
    CPU_STAGES,
    MIN_CHANGE_PCT,
    NOISE_LEVEL,
    ONE_NIC_ROWS,
    OUTCOMES,
    RE_TIMED_ROW,
    SAMPLED,
    SESSIONS,
    TASKLET_ROWS,
    TIMED,
    Row,
    Scoring,
)

BAR_PCT = 25  # where a difference bar ends; most changes are a few percent

# The threads of an instance by what they do, the rows of CPU_STAGES, and its columns:
# the CPUs the threads of a kind ran on, which kinds can share, their CPU time over
# those CPUs, and per frame.
STAGES = ("scheduler", "application", "codec", "other", "all")
STAGE_COLS = ("(CPUs)", "utilization (%)", "per frame (ms)")
STAGE_TEXT = {
    "scheduler": "Schedulers: send or receive the packets",
    "application": "Application threads: fill or read the frames, and convert them",
    "codec": "Codec: an st22p plugin's threads, which encode or decode the frames",
    "other": "Other: MTL's control threads, EAL, the main thread",
    "all": "All threads, a CPU that kinds share counted once",
}

# A change takes a light tint of the page's status colors, or grey with no better
# direction, and also its mark and the better value in bold, so color is never its only
# sign. A cmp table has the baseline in column 2 and the candidate in 3, a scored one
# also the change, noise, rounds and outcome; a tm table holds _cell()s, of call times
# or, as stg, of CPU by stage. Their heads stay in view as their rows scroll.
STYLE = """
:root{--i:#229954;--i-tint:#cbecd9;--r:#e74c3c;--r-tint:#f9d4d0;--d-tint:#efefef}
.sw::before{content:"";display:inline-block;width:9px;height:9px;border-radius:50%;
  margin:0 4px 0 2px}
.sw.i::before{background:var(--i)}
.sw.r::before{background:var(--r)}
table.cmp,table.tm{overflow:visible}
table.cmp th,table.tm th{background:#f3f5f8;color:var(--brand);text-transform:none;
  border-bottom:2px solid var(--border);position:sticky;top:0;z-index:1}
table.cmp td,table.tm td{padding:6px 12px}
table.scored tr:nth-child(even),table.tm tr:nth-child(even){background:none}
table.scored tr.i td,table.tm td.i{background:var(--i-tint)}
table.scored tr.r td,table.tm td.r{background:var(--r-tint)}
table.scored tr.d td,table.tm td.d{background:var(--d-tint)}
tr.i td:first-child,table.tm td.i{box-shadow:inset 3px 0 var(--i)}
tr.r td:first-child,table.tm td.r{box-shadow:inset 3px 0 var(--r)}
tr.d td:first-child,table.tm td.d{box-shadow:inset 3px 0 var(--text-muted)}
table.scored td:last-child,table.tm td.u{color:var(--text-muted)}
table.scored tr.i td:last-child,table.scored tr.r td:last-child,
table.scored tr.d td:last-child{color:var(--text);font-weight:700}
table.scored,table.tm{table-layout:fixed}
table.scored th:nth-child(1){width:22%}
table.scored th:nth-child(2),table.scored th:nth-child(3){width:12%}
table.scored th:nth-child(4){width:17%}
table.scored th:nth-child(5){width:7%}
table.scored th:nth-child(6){width:12%}
table.scored td,table.tm td{font-variant-numeric:tabular-nums}
table.scored td:nth-child(2),table.scored td:nth-child(3),table.scored td:nth-child(5),
table.scored td:nth-child(6),table.scored th:nth-child(2),table.scored th:nth-child(3),
table.scored th:nth-child(5),table.scored th:nth-child(6),
table.tm td:nth-child(n+3),table.tm th:nth-child(n+3){text-align:right}
table.tm th:nth-child(1){width:22%}
table.tm th:nth-child(2){width:9%}
table.tm small{display:block;font-size:.85em;color:var(--text-muted)}
table.tm tr.next td{border-top:2px solid var(--border)}
.bar{display:inline-block;position:relative;width:60px;height:6px;margin-right:8px;
  border-radius:3px;background:#e8ecf1;vertical-align:middle}
.bar::before{content:"";position:absolute;left:50%;top:-2px;width:1px;height:10px;
  background:#a9b3c1}
.bar i{position:absolute;top:0;height:100%;border-radius:3px;background:#b8c0cc}
tr.i .bar i{background:var(--i)}
tr.r .bar i{background:var(--r)}
tr.d .bar i{background:var(--text-muted)}
.sec h3{color:var(--brand);background:#f1f2f4;border-left-color:var(--brand)}
table.scored td{overflow-wrap:anywhere}
.verdict{padding:12px 16px;margin-bottom:14px;border-radius:6px;line-height:1.8;
  background:#f8f9fb;border-left:4px solid var(--border)}
.verdict.i{border-left-color:var(--i);background:var(--i-tint)}
.verdict.r{border-left-color:var(--r);background:var(--r-tint)}
.note{font-size:.82em;color:var(--text-muted);margin:8px 0}
table.stg th:nth-child(1){width:34%}
table.stg th:nth-child(2),table.stg td:nth-child(2){width:12%;text-align:right}
table.stg tr:last-child td{border-top:2px solid var(--border)}
"""


def _places(v: float) -> int:
    """The decimals of *v* in the report: none from 100 or for an integer, two from 1,
    three significant digits below."""
    if abs(v) >= 100 or v == int(v):
        return 0
    return 2 if abs(v) >= 1 else 2 - math.floor(math.log10(abs(v)))


def _fmt(v) -> str:
    return "n/a" if v is None else f"{v:,.{_places(v)}f}"


def cells(r: Row) -> list[str]:
    """The report's columns of *r*; a difference that is no change reads "~", one from
    0 says so."""
    if r.diff is None:
        diff = "n/a"
        if r.a == 0 and r.b:
            diff = (
                "~ (from 0)"
                if Scoring.no_change(Scoring.change(r), r.noise)
                else "from 0"
            )
    elif Scoring.no_change(r.diff, r.noise):
        diff = f"~ ({r.diff:+.1f}%)"
    else:
        diff = f"{r.diff:+.1f}%"
    noise = "n/a" if r.noise is None else f"±{r.noise:.1f}%"
    a, b = _fmt(r.a), _fmt(r.b)
    # a decimal more for two values that differ beyond float rounding but print alike;
    # no more, as digits below the noise tell nothing
    if a == b and None not in (r.a, r.b) and not math.isclose(r.a, r.b):
        places = max(_places(r.a), _places(r.b)) + 1
        a, b = f"{r.a:,.{places}f}", f"{r.b:,.{places}f}"
    return [r.metric, a, b, diff, noise]


def _groups(rows: list[Row]) -> list[tuple[str, list[Row]]]:
    """*rows* under the titles of their groups, in group order."""
    groups: dict = {}
    for r in rows:
        groups.setdefault(Scoring.group(r.metric)[:2], []).append(r)
    return [(title, items) for (_, title), items in sorted(groups.items())]


def _table(head, rows: list[str], cls: str = "mx") -> str:
    """A table of the header cells *head* and the <tr> lines *rows*, all HTML."""
    ths = "".join(f"\n<th>{h}</th>" for h in head)
    return "\n".join([f'<table class="{cls}"><tr>{ths}', "</tr>", *rows, "</table>"])


def _text_table(head: list, rows: list[list], cls: str = "mx") -> str:
    tds = ("".join(f"<td>{html.escape(str(c))}</td>" for c in row) for row in rows)
    return _table(map(html.escape, head), [f"<tr>{t}</tr>" for t in tds], cls)


def _values(r: Row) -> tuple[str, ...]:
    """The class, mark and Outcome cell of *r*, and its A, B, change and noise, the
    better value bold: the baseline in a regression, the candidate in an improvement."""
    out = Scoring.outcome(r)
    cls, mark = OUTCOMES[out]
    why = f"{mark} {out} ({Scoring.confidence(r)})" if mark else out
    _, a, b, diff, noise = map(html.escape, cells(r))
    a = f"<b>{a}</b>" if cls == "r" else a
    b = f"<b>{b}</b>" if cls == "i" else b
    return cls, mark, why, a, b, diff, noise


def _bar(r: Row) -> str:
    """The candidate's difference as a bar from the middle of a track that ends at
    -BAR_PCT and +BAR_PCT."""
    if r.diff is None:
        return ""
    width = min(abs(r.diff), BAR_PCT) / BAR_PCT * 50
    left = 50 if r.diff > 0 else 50 - width
    return (
        f'<span class="bar"><i style="left:{left:.1f}%;width:{width:.1f}%"></i></span>'
    )


def _per_round(r: Row) -> str:
    """The candidate's difference in each round, in percent, whole from 10."""
    text = (f"{d:+.0f}%" if abs(d) >= 10 else f"{d:+.1f}%" for d in r.rounds)
    return " / ".join(text) or "n/a"


def _direction(metric: str) -> str:
    """The arrow of the better direction of *metric*, if it has one."""
    flags = Scoring.group(metric)[2]
    return "" if "=" in flags else " ↑" if "+" in flags else " ↓"


def _cmp_table(items: list[tuple[str, Row]], names: dict) -> str:
    """A table of both builds, a row of each of *items*, (label, row), in the class of
    its outcome."""
    head = [
        "Metric",
        f"Baseline<br>{html.escape(names['A'])}",
        f"Candidate<br>{html.escape(names['B'])}",
        "Change",
        "Noise",
        "Rounds",
        "Outcome",
    ]
    rows = []
    for label, r in items:
        cls, _, why, a, b, diff, noise = _values(r)
        cols = (
            f"<td>{html.escape(label + _direction(r.metric))}</td><td>{a}</td>"
            f"<td>{b}</td><td>{_bar(r)}{diff}</td><td>{noise}</td>"
            f"<td>{_per_round(r)}</td><td>{html.escape(why)}</td>"
        )
        rows.append(f'<tr class="{cls}">{cols}</tr>' if cls else f"<tr>{cols}</tr>")
    return _table(head, rows, "mx cmp scored")


def _by_size(items: list[tuple[str, Row]]) -> list[tuple[str, Row]]:
    """*items*, (label, row), regressions first, then improvements and differences, each
    by its size; the others after them in their order."""
    rank = {o: i for i, o in enumerate(CHANGES)}

    def key(item):
        out = Scoring.outcome(item[1])
        return (
            (rank[out], -abs(Scoring.change(item[1])))
            if out in rank
            else (len(rank), 0)
        )

    return sorted(items, key=key)


def _cell(r: Row | None) -> str:
    """A cell of both builds' values of *r*, the better one in bold, and below them the
    change and the noise, in the class of its outcome, muted for no change; its title
    gives its outcome and rounds."""
    if r is None:
        return '<td class="u">n/a</td>'
    cls, mark, why, a, b, diff, noise = _values(r)
    below = " ".join(x for x in (mark, diff, noise) if x and x != "n/a") or diff
    title = html.escape(f"{why}; rounds {_per_round(r)}")
    return (
        f'<td class="{cls or "u"}" title="{title}">{a} → {b}<small>{below}</small></td>'
    )


def _matrix(rows: list[Row]) -> str:
    """The call times of *rows* as one table: a row per call and scheduler and a _cell()
    per stat that a build has."""
    grid: dict = {}
    for r in rows:
        m = RE_TIMED_ROW.fullmatch(r.metric)
        grid.setdefault((m[2], int(m[1])), {})[m[3]] = r
    shown = {
        s for g in grid.values() for s, r in g.items() if (r.a, r.b) != (None, None)
    }
    stats = [s for s in CALL_STATS if s in shown]
    trs, last = [], None
    for (call, sch), g in sorted(grid.items()):
        tds = "".join(_cell(g.get(stat)) for stat in stats)
        first = ' class="next"' if last is not None and call != last else ""
        last = call
        trs.append(
            f"<tr{first}><td>{html.escape(call)}</td><td>sch_{sch}</td>{tds}</tr>"
        )
    return _table(["Call", "Scheduler", *(f"{s} (us) ↓" for s in stats)], trs, "mx tm")


def _stages(rows: list[Row]) -> str:
    """The rows of CPU_STAGES as one table, a row per stage of _cell()s."""
    by = {r.metric: r for r in rows}
    trs = []
    for stage in STAGES:
        if stage == "codec" and not any(f"codec threads {c}" in by for c in STAGE_COLS):
            continue  # st22p's alone
        tds = "".join(_cell(by.get(f"{stage} threads {c}")) for c in STAGE_COLS)
        trs.append(f"<tr><td>{STAGE_TEXT[stage]}</td>{tds}</tr>")
    head = ["Threads", "CPUs", "utilization (%)", "CPU per frame (ms) ↓"]
    return _table(head, trs, "mx tm stg")


def _tables(groups: list[tuple[str, list[Row]]], names: dict) -> str:
    """Each of *groups* under its title: the CPU of each stage as _stages() and one of
    call times as a single _matrix(), the first of them after a note on how their cells
    read, and any other as a table of all its rows."""
    parts, noted = [], False
    for title, rows in groups:
        parts.append(f"<h3>{html.escape(title)}</h3>")
        if title not in (CPU_STAGES, TIMED, SESSIONS):
            parts.append(_cmp_table([(r.metric, r) for r in rows], names))
            continue
        if not noted:
            parts.append(
                '<div class="note">In each cell the baseline → the candidate, the better '
                "one in bold, and below them the change and the noise; a cell's title "
                "gives its outcome and its rounds.</div>"
            )
            noted = True
        parts.append(_stages(rows) if title == CPU_STAGES else _matrix(rows))
    return "\n".join(parts)


def _details(title: str, parts: list[str], opened: bool = False) -> str:
    """A section that a click folds or unfolds: the setup, or the instances as they ran."""
    body = "\n".join(parts)
    return (
        f'<div class="sec"><details{" open" * opened}><summary><b>{title}</b></summary>'
        f'<div class="db">{body}</div></details></div>'
    )


def _note(text: str) -> str:
    return f'<div class="note">{html.escape(text)}</div>'


def _call(metric: str) -> str:
    """*metric* as a row of mixed tables reads, a call time by its call and scheduler."""
    m = RE_TIMED_ROW.fullmatch(metric)
    return f"{m[2]} on sch_{m[1]}, {m[3]} (us)" if m else metric


def _verdict(
    valid: list[dict], rows: dict, keys: list, names: dict, overloaded=()
) -> str:
    """The verdict box: what the candidate does to the key rows *keys*, (label, row),
    its largest regression and improvement, which *overloaded* roles it scores on their
    frames, the losses and the worst sessions, and the rule of a change."""
    count = Counter(Scoring.outcome(r) for _, r in keys)
    reg, imp, n = count["regression"], count["improvement"], len(keys)
    lines, cls = [], ""
    # the build in slot 0 of each valid round
    first = Counter(r["order"][0] for r in valid)
    if len(valid) < 3 or len(first) < 2:
        lines.append(
            "Under 3 valid rounds, or with B in one slot only, there is no noise "
            "estimate, so no change is scored."
        )
    elif not n:
        lines.append("The builds share no key metric.")
    else:
        cls = "r" if reg else "i" if imp else ""
        if reg:
            lines.append(f"❌ {names['B']} regresses {reg} of the {n} key metrics")
            lines[-1] += f" and improves {imp or 'none'}."
        elif imp:
            lines.append(f"✅ {names['B']} improves {imp} of the {n} key metrics and")
            lines[-1] += " regresses none."
        else:
            lines.append(f"{names['B']} changes none of the {n} key metrics.")
        # a loss from 0 has no size, and the loss line below has it
        ranked = [x for x in _by_size(keys) if x[1].a]
        extremes = []
        for word, out in (("Worst", "regression"), ("Best", "improvement")):
            label, r = next(
                (x for x in ranked if Scoring.outcome(x[1]) == out), ("", None)
            )
            if r:
                extremes.append(
                    f"{word}: {label} {r.diff:+.1f}% ({Scoring.confidence(r)})."
                )
        if extremes:
            lines.append(" ".join(extremes))
    if overloaded:
        lines.append(
            f"{' and '.join(r.upper() for r in overloaded)}: the builds delivered "
            "different frame rates, as under overload, so the verdict scores those, the "
            "costs of a frame or a packet and the losses and late frames, but not again "
            "an RX at the rate of its TX; the tables still mark the costs of a second, "
            "which grow with the frames."
        )
    every = [(role.upper(), r) for role, role_rows in rows.items() for r in role_rows]
    lost = [
        f"{role} {r.metric} {_fmt(r.a)} → {_fmt(r.b)}"
        for role, r in every
        if r.metric in LOSS_ROWS and (r.a or r.b)
    ]
    fps = "; ".join(
        f"{role} {_fmt(r.a)} → {_fmt(r.b)}"
        for role, r in every
        if r.metric == "fps (worst session)"
    )
    at = f"; the worst session at {fps} fps" if fps else ""
    if lost:
        lines.append(f"⚠️ Loss or late frames: {'; '.join(lost)}{at}.")
    else:
        lines.append(f"No loss or late frames{at}.")
    rounds = len(valid)
    lines.append(
        f"{rounds} valid round{'s' * (rounds > 1)}, B in slot 0 in {first['B']} and in "
        f"slot 1 in {first['A']}. A change is at least {MIN_CHANGE_PCT:g}% and outside "
        f"the noise: the {100 * NOISE_LEVEL:g}% confidence interval, by Student's t, of "
        "B - A, taken within each round, over the rounds with B in either slot alike, "
        "so that a slot effect drops out."
    )
    head, *rest = map(html.escape, lines)
    attr = f"verdict {cls}" if cls else "verdict"
    return f'<div class="{attr}"><b>{head}</b><br>{"<br>".join(rest)}</div>'


def _summary(
    valid: list[dict], hosts: dict, names: dict, styled: bool = True, one_nic=False
) -> str:
    """The verdict on the key rows of the roles over the *valid* rounds, those rows, the
    regressions first, the st22p codec's times, the tasklet call times and, when the
    builds use *one_nic*, ONE_NIC_ROWS outside the verdict, and which build lacks
    tasklet rows; its legend tells of the colors and the bars only when *styled*."""
    p = ['<div class="sec"><h2>Summary</h2>']
    if not valid:
        p.append(
            '<div class="verdict">No valid round: the builds are not compared.</div>'
        )
        return "\n".join(p + ["</div>"])
    rows = {role: Scoring.compare(valid, role) for role in hosts}
    overloaded = [
        role
        for role in hosts
        if any(
            r.metric == MEAN_FPS and Scoring.outcome(r) in CHANGES for r in rows[role]
        )
    ]

    def items(keep):
        return [
            (f"{role.upper()} · {_call(r.metric)}", r)
            for role in hosts
            for r in sorted(rows[role], key=lambda r: Scoring.group(r.metric)[0])
            if keep(r, role)
        ]

    def follows(r):  # an RX frame rate at its TX's, in both builds
        tx = next((t for t in rows.get("tx", ()) if t.metric == r.metric), None)
        return tx is not None and all(
            None not in (got, sent)
            and abs(got - sent) <= (1 - FPS_TOLERANCE_PCT) * sent
            for got, sent in ((r.a, tx.a), (r.b, tx.b))
        )

    def one_nic_row(r, role):
        return one_nic and (role, r.metric) in ONE_NIC_ROWS

    def key(r, role):
        # the frame rates of an RX that gets what its TX sends restate the TX's
        higher = "+" in Scoring.group(r.metric)[2]
        if role == "rx" and higher and follows(r):
            return False
        return not one_nic_row(r, role) and Scoring.is_key_row(r, role in overloaded)

    def both(pattern):  # its rows that both builds have
        return items(
            lambda r, _: pattern.fullmatch(r.metric) and None not in (r.a, r.b)
        )

    keys = items(key)
    p.append(_verdict(valid, rows, keys, names, overloaded))
    every = Counter(Scoring.outcome(r) for role in hosts for r in rows[role])
    tally = " · ".join(f"{OUTCOMES[o][1]} {o}: {every[o]}".strip() for o in OUTCOMES)
    p.append(_note(f"All {every.total()} rows: {tally}"))
    one_nic_rows = items(
        lambda r, role: one_nic_row(r, role) and None not in (r.a, r.b)
    )
    for title, shown in (
        ("Key metrics", keys),
        ("Encode and decode times, avg and p99, outside the verdict", both(CODEC_ROWS)),
        ("Tasklet call times, avg and p99, outside the verdict", both(TASKLET_ROWS)),
        ("Outside the verdict with both builds on one NIC", one_nic_rows),
    ):
        if shown:
            p += [f"<h3>{title}</h3>", _cmp_table(_by_size(shown), names)]
    notes = dict.fromkeys(
        n for role in hosts for n in _tasklet_notes(rows[role], names)
    )
    p += map(_note, notes)
    if one_nic_rows:
        p.append(
            _note(
                "With both builds on one NIC, the verdict leaves out RX memory "
                "bandwidth: A/A runs read it apart, for rounds at a time, for a cause "
                "not yet known (doc/development/perf_compare.md §3.3)."
            )
        )
    high, medium = (100 * level for _, level in CONFIDENCE)
    grey = ", in grey" if styled else ""
    bar = f" The bar of a change ends at -{BAR_PCT}% and +{BAR_PCT}%." if styled else ""
    cpus = "the CPUs of every kind of thread but the schedulers"
    st22p = any(r.metric.startswith("st22p ") for role in hosts for r in rows[role])
    unscored = f", {cpus} and st22p's encode to send" if st22p else f" and {cpus}"
    floor = ", and that of an st22p p50 or p99 its 0.1 ms bucket" if st22p else ""
    p.append(
        '<div class="note">A change of the candidate is a <span class="sw r">'
        'regression</span> ❌ or an <span class="sw i">improvement</span> ✅: lower '
        "for a cost, ↓ after the metric, higher for the frame rate, ↑. ➖ marks a row "
        f"with no better direction that differs{grey}: the clock, IPC, the cache "
        "footprint, hits and miss ratio, the port rates, the re-plans, the utilization"
        f"{unscored}. The better "
        f"value is bold. A change is of high confidence when it is outside its {high:g}% "
        f"interval too, medium outside its {medium:g}% one and low else; Rounds gives "
        "the candidate's difference in each valid round that has the row in both "
        "builds, in % of the baseline's mean. "
        "The noise of a loop or call time is at least one step of "
        f"what MTL prints{floor}.{bar} The summary leaves out a row that a build lacks."
        "</div>"
    )
    return "\n".join(p + ["</div>"])


def _tasklet_notes(rows: list[Row], names: dict) -> list[str]:
    """Which build lacks the sampled tasklet counters or the percentiles of the
    timed calls."""
    if not rows:
        return []
    sampled = [r for r in rows if Scoring.group(r.metric)[1] == SAMPLED]
    timed = {r.metric: r for r in rows if RE_TIMED_ROW.fullmatch(r.metric)}

    def without(has) -> str:
        sides = (("a", names["A"]), ("b", names["B"]))
        return " and ".join(name for side, name in sides if not has(side))

    def percentiles(side: str) -> bool:
        return not any(
            getattr(r, side) is None
            and getattr(timed[m.replace(" p90,", " avg,")], side) is not None
            for m, r in timed.items()
            if m.endswith(" p90, timed (us)")
        )

    notes = []
    if who := without(lambda side: any(getattr(r, side) is not None for r in sampled)):
        notes.append(
            f"No sampled tasklet counters from {who}, whose MTL has no "
            "sys:tasklet_stat probe."
        )
    if who := without(percentiles):
        notes.append(f"No p90, p95 or p99 from {who}, whose MTL does not print them.")
    return notes


def _platform_text(plat: dict) -> dict:
    """*plat* as HTML text, without the host's own MTL and DPDK: each build has its own."""
    text = {
        name: {k: html.escape(str(v)) for k, v in plat.get(name, {}).items()}
        for name in ("sw_configuration", "hw_configuration")
    }
    text["sw_configuration"].update(
        dict.fromkeys(("mtl_version", "dpdk_driver"), "per build, see Builds")
    )
    return text


def _numbers(stream: str) -> list[int]:
    return [int(n) for n in re.split(r"[.:]", stream)]


def _compliance(passes: list[dict], names: dict) -> str:
    """The compliance pass of each build: how many of its streams LIST found compliant,
    and each that it did not or could not judge, with its page on LIST, which keeps
    the captures."""
    counts, rows = [], []
    for p in passes:
        name, verdicts = names[p["label"]], p["verdicts"]
        good = sum(map(compliant, verdicts.values()))
        unjudged = sum("why" in v for v in verdicts.values())
        result = "; ".join(p["problems"] + p["notes"]) or "valid"
        bad = len(verdicts) - good - unjudged
        counts.append([name, len(verdicts), good, bad, unjudged, result])
        # by address and port as numbers
        for stream, v in sorted(verdicts.items(), key=lambda x: _numbers(x[0])):
            if "why" in v:
                rows.append([name, stream, "not judged", "", "", "", "", v["why"], ""])
            elif not compliant(v):
                checks = ", ".join(v["failed"]) or "-"
                vrx, tro = (
                    "-" if None in v[k] else " to ".join(map(str, v[k]))
                    for k in ("vrx", "tro_us")
                )
                cls, cinst = ("-" if v[k] is None else v[k] for k in ("class", "cinst"))
                rows.append(
                    [name, stream, cls, checks, cinst, vrx, tro, "", v.get("link")]
                )
    p = [
        '<div class="sec"><h2>Compliance</h2>',
        _text_table(
            ["Build", "Streams", "Compliant", "Not compliant", "Not judged", "Result"],
            counts,
        ),
    ]
    if rows:
        head = ["Build", "Stream", "LIST", "Failed checks", "Cinst max", "VRX"]
        head = [*head, "TRO (us)", "Not judged as", "On LIST"]
        trs = []
        for *cols, link in rows:
            tds = "".join(f"<td>{html.escape(str(c))}</td>" for c in cols)
            page = f'<a href="{html.escape(link)}">page</a>' if link else ""
            trs.append(f"<tr>{tds}<td>{page}</td></tr>")
        p.append(_table(map(html.escape, head), trs))
    p += [
        _note(
            f"EBU LIST on every stream, each build alone in slot 0, captured {CAPTURE_S} s "
            "a stream on the companion: compliant is within ST 2110-21 type N, as MTL "
            "signals, and every check of LIST (doc/development/perf_compare.md §4.6)."
        ),
        "</div>",
    ]
    return "\n".join(p)


def _results(
    labels,
    args,
    slots,
    rounds,
    styled,
    single_core,
    inputs=(),
    compliance=(),
    one_nic=False,
) -> list[str]:
    """The builds, the rounds, the summary, the compliance passes and the tables of each
    role; *styled* for a page with the report's style. *single_core* is the roles whose
    instances had one scheduler; *inputs* the (input, value) rows of every input of the
    run, as the workflow names them, under the builds; *compliance* the passes of
    CompliancePass.run(), each its label, verdicts, problems and notes; *one_nic* when
    both builds ran on one NIC, as with nics single.
    """
    valid = [r for r in rounds if not r["problems"]]
    hosts = {s["role"]: s["host"] for s in slots}
    names = Scoring.build_names(labels)
    builds = [
        ["Build", labels["A"], labels["B"]],
        ["Extra RxTxApp arguments", args["A"] or "-", args["B"] or "-"],
    ]
    # the builds whose instances ran with a DMA device, as their launches say
    dma = {
        x["label"]
        for r in rounds
        for x in r["launches"]
        if "--dma_dev" in x["script"].split()
    }
    if dma:
        builds.append(
            ["RX copies with DMA", *("yes" if x in dma else "no" for x in "AB")]
        )
    if single_core:
        roles = " and ".join(r.upper() for r in single_core)
        builds.append(["Single core", roles, roles])
    runs = [
        [
            n,
            *(names[x] for x in r["order"]),
            "; ".join(r["problems"] + r["notes"]) or "valid",
        ]
        for n, r in enumerate(rounds, 1)
    ]
    p = [
        '<div class="sec"><h2>Builds</h2>',
        _text_table(["", "Baseline", "Candidate"], builds, "mx cmp"),
        *([_text_table(["Input", "Selected"], inputs, "kv")] if inputs else []),
        "</div>",
        '<div class="sec"><h2>Rounds</h2>',
        _text_table(["Round", "Slot 0", "Slot 1", "Result"], runs),
        "</div>",
        _summary(valid, hosts, names, styled, one_nic),
        *([_compliance(compliance, names)] if compliance else []),
    ]
    for role, host in hosts.items():
        title = f"{role.upper()} ({html.escape(host)})"
        rows = Scoring.compare(valid, role)
        tables = _tables(_groups(rows), names)
        notes = map(_note, _tasklet_notes(rows, names))
        p += [f'<div class="sec"><h2>{title}</h2>', tables, *notes, "</div>"]
    return p


class Report:
    """The pages of a run: perf_compare.html and the summary of the job."""

    @staticmethod
    def summary(
        labels,
        args,
        slots,
        rounds,
        single_core=(),
        inputs=(),
        compliance=(),
        one_nic=False,
    ) -> str:
        """The report as the job summary shows it, which keeps no style: the builds and
        the inputs, the rounds, the summary, the compliance passes and the tables of
        each role; the full report adds the setup and the instances."""
        title = html.escape(f"MTL perf-compare: {labels['B']} against {labels['A']}")
        p = _results(
            labels, args, slots, rounds, False, single_core, inputs, compliance, one_nic
        )
        return "\n".join([f"<h2>{title}</h2>", *p])

    @staticmethod
    def html(
        labels,
        args,
        details,
        slots,
        rounds,
        platforms,
        single_core=(),
        inputs=(),
        compliance=(),
        one_nic=False,
    ) -> str:
        """The report of a case: its builds, its rounds, how B differs from A, then its
        setup and its instances as they ran.

        *details* are the rows of its test information, *slots* one dict per slot of
        each host (host, role, slot, cpus, isolated, cat, perf; dsa of an RX slot when a
        build uses DMA; pfs when the builds use both NICs), *rounds* the rounds as the
        case keeps them, with the launches of Round.run(), *platforms* the (label,
        platform_config.json) of the SUT and the companion, *single_core* the roles
        whose instances had one scheduler, *inputs* the (input, value) rows of every
        input of the run, *compliance* the passes of CompliancePass.run(), and *one_nic*
        whether both builds ran on one NIC.
        """
        title = f"MTL perf-compare: {labels['B']} against {labels['A']}"
        now = datetime.now().strftime("%Y-%m-%d %H:%M")
        p = [html_head(html.escape(title), now, STYLE)]
        p += _results(
            labels, args, slots, rounds, True, single_core, inputs, compliance, one_nic
        )
        info = _text_table(["Parameter", "Value"], details, "kv")
        p.append(_details("Test Information", [info], opened=True))
        placement = [
            [s["host"], s["role"].upper(), s["slot"], s["cpus"]]
            + ["yes" if s[k] else "no" for k in ("isolated", "cat", "perf")]
            for s in slots
        ]
        head = ["Host", "Role", "Slot", "CPUs", "isolcpus", "CAT", "perf"]
        for key, column in (("pfs", "PFs"), ("dsa", "DSA")):
            if any(key in s for s in slots):
                head.append(column)
                for row, s in zip(placement, slots):
                    row.append(s.get(key, "-"))
        # the SUT's label and platform, then the companion's
        texts = [
            (html.escape(label), _platform_text(plat)) for label, plat in platforms
        ]
        platform = [
            platform_html(*texts[0], *texts[1]),
            '<div class="section-title">Placement</div>',
            _text_table(head, placement),
        ]
        p.append(_details("Platform &amp; Topology", platform, opened=True))
        # A card per instance as it ran; the rounds run each build in both slots.
        names = Scoring.build_names(labels)
        hosts = {s["role"]: s["host"] for s in slots}
        runs: dict = {}
        for n, r in enumerate(rounds, 1):
            for x in r["launches"]:
                runs.setdefault((x["label"], x["role"], x["slot"]), (x, []))[1].append(
                    n
                )
        cards = []
        for (label, role, slot), (x, ns) in sorted(runs.items()):
            where = f"slot {slot} on {hosts[role]}, round{'s' * (len(ns) > 1)}"
            config = json.dumps(x["config"], indent=2)
            cards.append(
                f"<details><summary>{html.escape(names[label])} {role.upper()} in "
                f"{html.escape(where)} {', '.join(map(str, ns))}</summary>"
                f'<div class="db"><div class="cm"><b>Command:</b> '
                f'<code>{html.escape(x["script"])}</code></div>'
                f'<div class="cfg"><b>Test Configuration (JSON):</b>'
                f"<pre><code>{html.escape(config)}</code></pre></div></div></details>"
            )
        if cards:
            p.append(_details("Instance Details", cards))
        p.append("</div></body></html>")
        return "\n".join(p)
