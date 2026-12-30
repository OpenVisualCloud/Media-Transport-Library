#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-3-Clause
# Copyright(c) 2026 Intel Corporation

"""Compare performance results that exist, with no new run: read the
performance_results.json of one run and of one or more earlier runs, print Markdown and
write an HTML page (doc/development/perf_compare.md)."""

import argparse
import json
import re
import statistics
import sys
from datetime import datetime
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent.parent))

from generate_report import _anchor, _attr, _esc, _load, html_head  # noqa: E402
from mtl_engine.perf_compare import MIN_BANDWIDTH, MOST_NOISE  # noqa: E402
from mtl_engine.perf_ramp import LINE_RATE  # noqa: E402

# (key, title, unit, digits, what is better: 1 a higher value or -1 a lower one, the
# smallest change in percent, and the same with SPREAD_RUNS earlier runs or more).
# Runs of one build have two levels of the loop time and the CPU busy, about 10 % apart.
METRICS = (
    ("mem_mbps", "Memory bandwidth", "MB/s", 0, -1, 10.0, 5.0),
    ("loop_ns", "Scheduler loop", "ns", 0, -1, 12.0, 12.0),
    ("cpu_busy", "Session CPU busy", "MTL score", 1, -1, 12.0, 12.0),
    ("fps_min", "Worst session", "fps", 2, 1, 0.2, 0.2),
    ("mbps", "Network rate", "Mb/s per port", 0, 1, 1.0, 1.0),
)
TIMES = ("loop_ns", "cpu_busy")  # they depend on the count of cores
RATES = ("fps_min", "mbps")
SPREAD_RUNS = 3
TASKLET_LIMITS = (12.0, 12.0)
NOT_TRIED = "no larger load tried"
ROLES = {"sut": "SUT", "companion": "companion"}

NOTE = (
    "These are separate runs, possibly on different days, with no paired rounds and no "
    "confidence interval. “Higher” and “lower” are changes above 10 % of the memory "
    "bandwidth, 12 % of the loop time and the CPU busy, 0.2 % of the frame rate and 1 % of "
    f"the network rate. With {SPREAD_RUNS} or more earlier runs it is 5 % of the memory "
    "bandwidth, and a change inside their range is “not clear”. To confirm a change, run "
    "performance.yml with the input baseline."
)

CSS = """
.better{color:var(--good);font-weight:700}.worse{color:var(--bad);font-weight:700}
.muted{color:var(--text-muted)}.sec p{margin:8px 0}.scroll{overflow-x:auto}
table.mx td,table.mx th{padding:8px 10px}table.mx td{font-variant-numeric:tabular-nums}
table.mx td:not(:first-child){white-space:nowrap}
table.mx td.fact{white-space:normal;overflow-wrap:anywhere}
.warn{border-left:4px solid #fbb315;padding:8px 12px;margin:8px 0;background:var(--soft)}
.key i{display:inline-block;width:12px;height:12px;border-radius:3px;margin:0 6px 0 16px;
  vertical-align:-1px}
.charts{display:grid;grid-template-columns:repeat(auto-fit,minmax(480px,1fr));gap:12px 36px}
.charts svg{width:100%;height:auto;display:block}
svg text{font:12px system-ui,sans-serif;fill:var(--text)}
svg .better{fill:var(--good)}svg .worse{fill:var(--bad)}svg .muted{fill:var(--text-muted)}
.old{fill:var(--old);background:var(--old)}.new{fill:var(--new);background:var(--new)}
:root{color-scheme:light dark;--soft:#f8f9fb;--old:#9aa5b5;--new:#257de0;--good:#006c10;
  --bad:#c42b2c}
@media screen and (prefers-color-scheme:dark){
:root{--bg:#11151c;--card:#191e27;--border:#343c4a;--text:#e8ebf0;--text-muted:#a3adbb;
  --accent:#4b9ff0;--soft:#222936;--old:#737f90;--new:#338ced;--good:#3fca54;--bad:#ff7a7b}
.sec h2{color:var(--text)}details summary,details summary:hover,table.mx tr:hover,
table.mx tr:nth-child(even),table.mx tr:nth-child(even):hover{background:var(--soft)}
a{color:var(--accent)}}"""


def name(run: dict) -> str:
    """The branch and the commit of *run*."""
    branch, commit = run["branch"], run["commit"][:9]
    return commit if not branch or branch.startswith(commit) else f"{branch} {commit}"


def scenarios(run: dict) -> dict:
    """{(case, settings): case} of the cases of *run* that ran."""
    return {(c["case"], c["settings"]): c for c in run["cases"] if c["runs"]}


def loads(case: dict) -> dict:
    """{(in flight, sessions, cores): runs}. A load in flight is not the same as one with
    an app of its own: it is measured for a shorter time."""
    result = {}
    for in_flight, runs in ((False, case["runs"]), (True, case.get("above_goal", []))):
        for run in runs:
            key = (in_flight, run["sessions"], run["cores"])
            result.setdefault(key, []).append(run)
    return result


def passed(runs: list[dict]) -> bool:
    return any(run["passed"] for run in runs)


def decided_by(runs: list[dict]) -> str:
    """Who decided a load that failed: MTL only when it failed most of the *runs*."""
    others = [run["decided_by"] for run in runs if run["decided_by"] != "MTL"]
    return "MTL" if 2 * len(others) < len(runs) else others[-1]


def value(run: dict, key: str):
    """A metric of *run*, or None. A file from before "metrics" has two of them, with 0
    for no value."""
    measured = run.get("metrics", {}).get(key)
    return run.get(key) or None if measured is None else measured


def most(case: dict) -> dict:
    """The most sessions of *case*: from "low", the most that passed, up to "high", which is
    below the smallest load that MTL failed. "by_hand": only some loads were tried."""
    if best := case.get("achieved"):
        by_mtl = best["limit"].startswith("MTL")
        return dict(
            low=best["sessions"],
            high=best["sessions"] if by_mtl else float("inf"),
            limit="MTL" if by_mtl else best["limit"],
            cores=best["cores"],
            tried=best["cores"],
            by_hand=False,
        )
    runs = [run for run in case["runs"] if run["passed"]]
    best = max(runs, key=lambda run: run["sessions"], default={"sessions": 0})
    failed = {
        load[1]: decided_by(tries)
        for load, tries in sorted(loads(case).items())
        if load[1] > best["sessions"]
    }
    limit = "MTL" if "MTL" in failed.values() else [*failed.values(), NOT_TRIED][0]
    return dict(
        low=best["sessions"],
        high=min(
            (s - 1 for s, by in failed.items() if by == "MTL"), default=float("inf")
        ),
        limit=limit,
        cores=best.get("cores_used"),
        tried=best.get("cores"),
        by_hand=True,
    )


def compare(limits: tuple, better: int, old: list, new: list, spread: bool):
    """The medians of *old* and *new*, one or more values each, and what changed, or None.
    With *spread*, *old* has enough runs to show how much they differ. *limits* has the
    smallest change without and with it."""
    old, new = ([v for v in side if v is not None] for side in (old, new))
    if not old or not new:
        return None
    a, b = statistics.median(old), statistics.median(new)
    result = "similar"
    if abs(b - a) > a * limits[spread] / 100:
        result = "better" if (b > a) == (better > 0) else "worse"
        if spread and min(new) <= max(old) and max(new) >= min(old):
            result = "not clear"
    change = 100 * (b - a) / a if a else None
    return dict(a=a, b=b, low=min(old), high=max(old), change=change, result=result)


def judge_most(old: dict, new: dict) -> str:
    cores = {old["tried"], new["tried"]} - {None}  # None: no load passed
    if (old["by_hand"] or new["by_hand"]) and len(cores) > 1:
        return "not judged"  # more cores carry more
    if new["low"] - old["high"] > MOST_NOISE:
        return "better"
    if old["low"] - new["high"] > MOST_NOISE:
        return "worse"
    exact = all(m["low"] == m["high"] or m["limit"] == LINE_RATE for m in (old, new))
    near = abs(new["low"] - old["low"]) <= MOST_NOISE
    return "same" if exact and near else "not judged"


def compare_most(olds: list[dict], new: dict) -> dict:
    """The most sessions of the earlier runs and of the new one. More than half of the
    earlier runs that can be judged must agree."""
    results = [judge_most(old, new) for old in olds]
    judged = [r for r in results if r != "not judged"] or results
    result = max(judged, key=judged.count)
    if 2 * judged.count(result) <= len(judged):
        result = "not clear"
    # The value to show is one that gave the result.
    agree = [o for o, r in zip(olds, results) if r == result] or olds
    old = sorted(agree, key=lambda m: m["low"])[(len(agree) - 1) // 2]

    def text(m: dict) -> str:
        if m["low"] == m["high"] or m["low"] and m["high"] == float("inf"):
            return str(m["low"])
        if m["low"]:
            return f"{m['low']} to {m['high']}"
        return "none" if m["high"] == float("inf") else f"under {m['high'] + 1}"

    return dict(
        a=old["low"],
        b=new["low"],
        low=min(o["low"] for o in olds),
        high=max(o["low"] for o in olds),
        limits=(old["limit"], new["limit"]),
        cores=(old["cores"], new["cores"]),
        text=(text(old), text(new)),
        change=None,
        result=result,
    )


def compare_load(load: tuple, olds: list[dict], new: dict) -> dict:
    """What changed at *load*, which some of *olds* ran."""
    ran = [runs[load] for runs in map(loads, olds) if load in runs]
    good = sum(map(passed, ran))
    old, now = [run for runs in ran for run in runs], loads(new)[load]
    carried = (2 * good > len(ran), passed(now))

    def mark(ok: int, count: int, runs: list[dict]) -> str:
        if ok:
            return "✓" if ok == count else f"✓ {ok}/{count}"
        by = decided_by(runs)
        return "✗" if by == "MTL" else f"✗ {by}"

    # A load that failed is no measure of the time that it needs.
    sides = [[r for r in s if r["passed"] or not passed(s)] for s in (old, now)]
    cores = [statistics.mode(r.get("cores_used") for r in side) for side in sides]
    same_cores = cores[0] == cores[1]

    def row(get, limits: tuple, better: int, judged: bool) -> dict | None:
        values = ([get(run) for run in side] for side in sides)
        result = compare(limits, better, *values, good >= SPREAD_RUNS)
        if result and not (judged and all(carried)):
            result["result"] = "not judged"
        return result

    metrics = {
        key: row(
            lambda r: value(r, key), limits, better, same_cores or key not in TIMES
        )
        for key, _, _, _, better, *limits in METRICS
    }
    if (mem := metrics["mem_mbps"]) and min(mem["a"], mem["b"]) < MIN_BANDWIDTH:
        mem["change"] = None  # with DMA the CPUs move nothing
        if max(mem["a"], mem["b"]) < MIN_BANDWIDTH and all(carried):
            mem["result"] = "similar"
    names = dict.fromkeys(
        t for r in now for t in r.get("metrics", {}).get("tasklets", ())
    )
    tasklets = {
        name: row(
            lambda r: r.get("metrics", {}).get("tasklets", {}).get(name),
            TASKLET_LIMITS,
            -1,
            same_cores,
        )
        for name in names
    }
    return {
        "load": load,
        "carried": carried,
        "marks": f"{mark(good, len(ran), old)} → {mark(passed(now), 1, now)}",
        "lost": carried == (True, False) and decided_by(now) == "MTL",
        "cores": None if same_cores else cores,
        "metrics": {k: v for k, v in metrics.items() if v},
        "tasklets": {k: v for k, v in tasklets.items() if v},
    }


def compare_case(olds: list[dict], new: dict) -> dict:
    shared = {load for case in olds for load in loads(case)} & set(loads(new))
    rows = [compare_load(load, olds, new) for load in sorted(shared)]
    return {
        "case": new["case"],
        "settings": new["settings"],
        "most": compare_most([most(case) for case in olds], most(new)),
        "loads": rows,
        # The largest load that both carried with a start of its own, or else in flight. If
        # there is none, one that one side carried.
        "main": max(
            rows,
            key=lambda r: (sum(r["carried"]), not r["load"][0], r["load"][1]),
            default=None,
        ),
    }


def warnings(olds: list[dict], new: dict) -> list[str]:
    """What else than MTL can make the runs different."""
    unknown = [name(run) for run in (*olds, new) if not run.get("hosts")]
    result = [f"The hosts are not known: {', '.join(unknown)}."] if unknown else []
    for old in olds:
        for role, facts in new.get("hosts", {}).items():
            before = old.get("hosts", {}).get(role, {})
            for fact in facts.keys() & before.keys():
                if facts[fact] != before[fact]:
                    result.append(
                        f"Another {fact} of the {ROLES[role]}: {before[fact]} in {name(old)}, "
                        f"{facts[fact]} now."
                    )
    return sorted(result)


def left_out(olds: list[dict], new: dict, label: str) -> str:
    """The scenarios that only one side ran, in one short line, or ""."""
    before = {s: None for old in olds for s in scenarios(old)}
    now = scenarios(new)

    parts = []
    for side, keys in (
        ("this run", [s for s in now if s not in before]),
        (label, [s for s in before if s not in now]),
    ):
        names = [
            f"{case} ({settings})" if settings else case for case, settings in keys
        ]
        if len(names) > 3:
            names[3:] = [f"{len(names) - 3} more"]
        if names:
            parts.append(f"only in {side}: {', '.join(names)}")
    return f"Not compared, {'; '.join(parts)}." if parts else ""


# ── Text of both formats ──────────────────────────────────────────────


def shown(row: dict, side: str, digits: int) -> str:
    """The value of *side*, "a" or "b"."""
    if "text" in row:
        return row["text"]["ab".index(side)]
    return f"{row[side]:,.{digits}f}"


def pair(row: dict | None, digits: int = 0) -> str:
    if not row:
        return "—"
    return " → ".join(shown(row, side, digits) for side in "ab")


def verdict(row: dict) -> str:
    """What changed, in words that do not depend on the color."""
    text = row["result"]
    if text in ("better", "worse"):
        text = "▲ higher" if row["b"] > row["a"] else "▼ lower"
    if row["change"] is None:
        return text
    return f"{text} ({round(row['change'], 1) + 0.0:+.1f} %)"  # not "-0.0"


def css(row: dict) -> str:
    return row["result"] if row["result"] in ("better", "worse") else "muted"


def load_name(row: dict | None) -> str:
    if not row:
        return "no equal load"
    in_flight, sessions, cores = row["load"]
    used = f", used {row['cores'][0]} → {row['cores'][1]}" if row["cores"] else ""
    return _load(sessions, cores) + used + (", in flight" if in_flight else "")


# A cell is a list of lines: (text, CSS class).


def value_cell(row: dict | None, digits: int = 0) -> list:
    if not row:
        return [("—", "muted")]
    return [(pair(row, digits), ""), (verdict(row), css(row))]


def load_cells(row: dict | None) -> list[list]:
    """The cells of a load: its name, its result and its metrics."""
    metrics, at = (row["metrics"] if row else {}), [(load_name(row), "")]
    if row:
        at.append((row["marks"], "worse" if row["lost"] else "muted"))
    return [
        at,
        *(value_cell(metrics.get(k), digits) for k, _, _, digits, *_ in METRICS),
    ]


def case_cells(case: dict) -> list[list]:
    """The cells of *case* in the summary, after its name."""
    most, rows = case["most"], case["loads"]
    limit, cores = (
        " → ".join(dict.fromkeys(str(v or "—") for v in most[key]))
        for key in ("limits", "cores")
    )
    a, b = (sum(row["carried"][i] for row in rows) for i in (0, 1))
    return [
        [*value_cell(most), (f"cores: {cores}, limit: {limit}", "muted")],
        [
            (
                f"{a} → {b} of {len(rows)}",
                "worse" if any(r["lost"] for r in rows) else "",
            )
        ],
        *load_cells(case["main"]),
    ]


HEADER = ("Scenario", "Most sessions", "Equal loads carried", "Compared at")
HEADER += tuple(f"{title} ({unit})" for _, title, unit, *_ in METRICS)


def md(text: str) -> str:
    """*text* in one line, with no Markdown and no HTML of its own."""
    escape = re.compile(r"[\\`*_~\[\]<>|&]|@(?=\w)|:(?=//)")
    return escape.sub(lambda m: f"&#{ord(m[0])};", " ".join(text.split()))


def markdown(cases: list[dict], title: str, notes: list[str]) -> str:
    """The summary of a CI run."""
    out = [f"### {md(title)}", "", *(f"- {md(n)}" for n in notes), ""]
    if cases:
        out += [f"| {' | '.join(HEADER)} |", "| --- " * len(HEADER) + "|"]
    for case in cases:
        cells = [[(f"{case['case']} {case['settings']}", "")], *case_cells(case)]
        text = (
            "<br>".join(
                f"**{md(t)}**" if c in ("better", "worse") else md(t) for t, c in cell
            )
            for cell in cells
        )
        out.append(f"| {' | '.join(text)} |")
    return "\n".join([*out, ""])


# ── HTML ──────────────────────────────────────────────────────────────


def html_cells(cells: list[list]) -> str:
    out = []
    for (text, kind), *more in cells:
        small = "".join(f'<br><small class="{c}">{_esc(t)}</small>' for t, c in more)
        out.append(
            f'<td class="n"><span class="{kind}">{_esc(text)}</span>{small}</td>'
        )
    return "".join(out)


def table(header, rows: list[str]) -> str:
    head = "".join(f"<th>{_esc(h)}</th>" for h in header)
    body = "".join(f"<tr>{row}</tr>" for row in rows)
    return f'<div class="scroll"><table class="mx"><tr>{head}</tr>{body}</table></div>'


def summary_row(case: dict) -> str:
    return (
        f'<td><a href="#{_anchor(case["case"] + case["settings"])}">{_esc(case["case"])}</a>'
        f"<br><small>{_esc(case['settings'])}</small></td>{html_cells(case_cells(case))}"
    )


def chart(title: str, unit: str, rows: list[tuple[str, dict]], digits: int) -> str:
    """Two bars for each scenario on one scale, with the range of the earlier runs."""
    width, bar, step, first = 560, 11, 54, 34
    top = max(max(r["a"], r["b"], r["high"]) for _, r in rows) or 1
    scale = (width - 80) / top
    out = [
        f'<svg viewBox="0 0 {width} {first + step * len(rows)}" role="img" '
        f'aria-label="{_attr(title)}">'
        f'<text y="15" style="font-size:14px;font-weight:700">{_esc(title)} '
        f'<tspan class="muted" style="font-weight:400">{_esc(unit)}</tspan></text>'
    ]
    for n, (label, row) in enumerate(rows):
        y = first + n * step
        out.append(
            f"<g><title>{_esc(label)}: {pair(row, digits)}, {verdict(row)}</title>"
            f'<text y="{y + 10}">{_esc(label)}</text>'
            f'<text x="{width}" y="{y + 10}" text-anchor="end" class="{css(row)}">'
            f"{verdict(row)}</text>"
        )
        for line, side, kind in ((y + 16, "a", "old"), (y + 29, "b", "new")):
            size = row[side] * scale
            text_x = size
            out.append(
                f'<rect class="{kind}" y="{line}" width="{size:.1f}" height="{bar}" rx="2"/>'
            )
            if side == "a" and row["low"] != row["high"]:
                text_x = row["high"] * scale
                out.append(
                    f'<path d="M{row["low"] * scale:.1f} {line + bar / 2}H{text_x:.1f}" '
                    'stroke="var(--text)" stroke-width="2"/>'
                )
            out.append(
                f'<text x="{text_x + 6:.1f}" y="{line + 10}">'
                f"{shown(row, side, digits)}</text>"
            )
        out.append("</g>")
    return "".join([*out, "</svg>"])


def charts(cases: list[dict]) -> str:
    """A graph for the most sessions and for each metric. A rate that no scenario changed
    has none."""

    def label(case: dict, load: bool) -> str:
        text = f"{case['case']} {case['settings']}".strip()
        return f"{text}: {load_name(case['main'])}" if load else text

    out = [chart("Most sessions", "", [(label(c, False), c["most"]) for c in cases], 0)]
    for key, title, unit, digits, *_ in METRICS:
        rows = [
            (label(c, True), c["main"]["metrics"][key])
            for c in cases
            if c["main"] and key in c["main"]["metrics"]
        ]
        if rows and (
            key not in RATES or any(r["result"] != "similar" for _, r in rows)
        ):
            out.append(chart(title, unit, rows, digits))
    return f'<div class="charts">{"".join(out)}</div>'


def case_html(case: dict) -> str:
    """Each equal load of *case*, and its tasklets, folded."""
    body = [table(HEADER[3:], [html_cells(load_cells(row)) for row in case["loads"]])]
    if case["main"] and (tasklets := case["main"]["tasklets"]):
        rows = [
            f"<td>{_esc(t)}</td>{html_cells([value_cell(r)])}"
            for t, r in tasklets.items()
        ]
        body.append(f"<p>Tasklets at {load_name(case['main'])}:</p>")
        body.append(table(("Tasklet", "Time of one call (ns)"), rows))
    title = f"{case['case']} {case['settings']}".strip()
    return (
        f'<details id="{_anchor(case["case"] + case["settings"])}"><summary>'
        f"{_esc(title)} — equal loads: {len(case['loads'])}</summary>"
        f'<div class="db">{"".join(body)}</div></details>'
    )


def runs_html(olds: list[dict], new: dict) -> str:
    """The commit, the date and the hosts of each run."""

    def fact(run: dict, role: str, key: str) -> str:
        return _esc(str(run.get("hosts", {}).get(role, {}).get(key, "not known")))

    def link(run: dict) -> str:
        url = run["run_url"]
        if not url.startswith("https://"):
            return "—"
        return f'<a href="{_attr(url)}">{_esc(url.rsplit("/", 1)[1])}</a>'

    runs = [*olds, new]
    rows = [
        ("Commit", [_esc(run["commit"]) for run in runs]),
        ("Start (UTC)", [_esc(run.get("started_at", "")[:16]) or "—" for run in runs]),
        ("CI run", [link(run) for run in runs]),
    ]
    for role, title in ROLES.items():
        facts = dict.fromkeys(
            k for run in runs for k in run.get("hosts", {}).get(role, {})
        )
        rows += [(f"{title}: {k}", [fact(run, role, k) for run in runs]) for k in facts]
    return table(
        ("", *(f"Earlier: {name(run)}" for run in olds), f"This run: {name(new)}"),
        [
            f"<td>{_esc(title)}</td>"
            + "".join(f'<td class="fact">{c}</td>' for c in cells)
            for title, cells in rows
        ],
    )


def html(
    cases: list[dict], olds: list[dict], new: dict, label: str, notes: list[str]
) -> str:
    """The page, with *notes* below the summary."""
    warned = "".join(f'<p class="warn">⚠ {_esc(n)}</p>' for n in warnings(olds, new))
    plain = "".join(f"<p><small>{_esc(n)}</small></p>" for n in notes)
    head = html_head(
        f"MTL performance against {_esc(label)}",
        f"{datetime.now():%Y-%m-%d %H:%M}",
        CSS,
    )
    key = (
        f'<p class="key"><i class="old"></i>{_esc(label)}'
        f'<i class="new"></i>{_esc(name(new))}</p>'
    )
    page = [
        head,
        f'<div class="sec"><h2>{_esc(label)} → {_esc(name(new))}</h2>'
        f"{table(HEADER, list(map(summary_row, cases))) if cases else ''}"
        f"{warned}{plain}</div>",
    ]
    if cases:
        page.append(f'<div class="sec"><h2>Graphs</h2>{key}{charts(cases)}</div>')
        page.append(
            f'<div class="sec"><h2>Each equal load</h2>{"".join(map(case_html, cases))}</div>'
        )
    page.append(f'<div class="sec"><h2>The runs</h2>{runs_html(olds, new)}</div>')
    return "\n".join([*page, "</div></body></html>"])


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("new", type=Path, help="performance_results.json of the run")
    parser.add_argument(
        "old", type=Path, nargs="+", help="the same file of each earlier run"
    )
    parser.add_argument("-o", "--output", default="performance_compare.html")
    args = parser.parse_args()
    new, *olds = (json.loads(f.read_text()) for f in (args.new, *args.old))
    label = name(olds[0])
    if len(olds) > 1:
        label = (
            f"{len(olds)} runs of {', '.join(dict.fromkeys(o['branch'] for o in olds))}"
        )
    before = [scenarios(old) for old in olds]
    cases = [
        compare_case([b[key] for b in before if key in b], case)
        for key, case in scenarios(new).items()
        if any(key in b for b in before)
    ]
    notes = [NOTE]
    if not cases:
        notes.append("The runs have no scenario in common, so there is no comparison.")
    if line := left_out(olds, new, label):
        notes.append(line)
    Path(args.output).write_text(html(cases, olds, new, label, notes))
    changed = [f"Warning: {w}" for w in warnings(olds, new)]
    print(markdown(cases, f"{label} → {name(new)}", changed + notes))


if __name__ == "__main__":
    main()
