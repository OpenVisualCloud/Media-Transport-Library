#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-3-Clause
# Copyright(c) 2026 Intel Corporation

"""Report the comparison of two builds: read the JSON files that
mtl_engine/perf_compare.py saved, print Markdown and write an HTML page."""

import argparse
import json
import sys
from collections import Counter
from datetime import datetime
from pathlib import Path

from generate_report import (
    _attr,
    _esc,
    _load_per_host_platforms,
    html_head,
    platform_html,
)

CSS = """
.better{color:var(--green);font-weight:700}.worse{color:var(--red);font-weight:700}
.sec p{margin:8px 0}"""
# None: the network or a host decided the run.
CARRIED = {True: "yes", False: "no", None: "not judged"}
HEADER = ("Metric", "A", "B", "Change", "Noise", "Result")


def notes(case: dict) -> list[str]:
    """The lines under the title of *case*."""
    runs = case["runs"]
    lines = [f"A: {case['names']['A']}. B: {case['names']['B']}."]
    for build in "AB":
        if failed := sum(r["build"] == build and r["passed"] is False for r in runs):
            lines.append(
                f"Build {build} did not carry the load in {failed} of "
                f"{len(runs) // 2} runs."
            )
    measured = {name for r in runs for name in r["metrics"]}
    if missing := measured - {row["metric"] for row in case["rows"]}:
        lines.append(f"Not compared, a run has no value: {', '.join(sorted(missing))}.")
    lines += case["notes"]
    if case["compliance"]:
        lines.append(f"ST 2110-21 compliance: {case['compliance_result']}.")
        for build, verdict in case["compliance"].items():
            lines.append(f"Compliance of {build}: {verdict['text']}")
    return lines


def cells(row: dict) -> list[str]:
    """The cells of *row*, in the order of HEADER."""
    if row["noise"] is not None:
        noise = f"± {row['noise']:.1f} %"
    else:  # one round, or a count
        noise = "-" if row["result"] == "not judged" else "n/a"
    below = row.get("below", {})  # a build that did not carry the first load
    a, b = (f"< {below[x]}" if x in below else f"{row[x.lower()]:.2f}" for x in "AB")
    return [
        row["metric"],
        a,
        b,
        "-" if row["change"] is None else f"{row['change']:+.1f} %",
        noise,
        row["result"],
    ]


def markdown(cases: list[dict]) -> str:
    """The tables of *cases* for the summary of a CI run."""
    out = []
    for case in cases:
        out += [f"### {case['title']}", "", *(f"- {n}" for n in notes(case)), ""]
        out += [
            f"| {' | '.join(HEADER)} |",
            "| --- | ---: | ---: | ---: | ---: | --- |",
        ]
        for row in case["rows"]:
            *values, result = cells(row)
            if result != "same":
                result = f"**{result}**"
            out.append(f"| {' | '.join([*values, result])} |")
        out.append("")
    return "\n".join(out)


def table(header, body, css="mx") -> str:
    """An HTML table; the cells are HTML."""
    rows = "".join(f"<tr>{''.join(f'<td>{c}</td>' for c in r)}</tr>" for r in body)
    head = "".join(f"<th>{_esc(h)}</th>" for h in header)
    return f'<table class="{css}"><tr>{head}</tr>{rows}</table>'


def colored(cell: str) -> str:
    """*cell* as HTML, in the color of a result."""
    return (
        f'<span class="{cell}">{cell}</span>'
        if cell in ("better", "worse")
        else _esc(cell)
    )


def case_html(case: dict) -> str:
    """The card of *case*: its result, and the values of each run folded."""
    names = list(dict.fromkeys(name for r in case["runs"] for name in r["metrics"]))
    values = [
        [str(r["round"]), r["build"], CARRIED[r["passed"]]]
        + [f"{r['metrics'][n]:.2f}" if n in r["metrics"] else "-" for n in names]
        for r in case["runs"]
    ]
    body = [f"<h2>{_esc(case['title'])}</h2>"]
    body += [f"<p>{_esc(n)}</p>" for n in notes(case)]
    for build, verdict in case["compliance"].items():
        links = " ".join(
            f'<a href="{_attr(group["url"])}">{n}</a>'
            for n, group in enumerate(verdict.get("groups", []), 1)
        )
        if links:
            body.append(f"<p>Captures of {build} on EBU LIST: {links}</p>")
    body.append(table(HEADER, [map(colored, cells(r)) for r in case["rows"]]))
    header = ["Round", "Build", "Carried the load", *names]
    body.append(
        "<details><summary>The values of each run</summary><div class='db'>"
        f"{table(header, [map(_esc, r) for r in values], 'st')}</div></details>"
    )
    return f'<div class="sec">{"".join(body)}</div>'


def html(cases: list[dict], platforms: dict, run_url: str) -> str:
    """The page of *cases*."""
    page = [
        html_head("MTL performance comparison", f"{datetime.now():%Y-%m-%d %H:%M}", CSS)
    ]
    overview = []
    for case in cases:
        count = Counter(row["result"] for row in case["rows"])
        overview.append(
            [_esc(case["title"])]
            + [str(count[r]) for r in ("better", "worse", "same", "not clear")]
            + [colored(case["compliance_result"] or "-")]
        )
    run = f'<p><a href="{_attr(run_url)}">CI run</a></p>' if run_url else ""
    header = ("Case", "Better", "Worse", "Same", "Not clear", "Compliance")
    page.append(
        f'<div class="sec"><h2>Metrics of B against A</h2>{run}{table(header, overview)}</div>'
    )
    page += map(case_html, cases)
    if platforms:
        left, *rest = sorted(platforms)
        right = rest[0] if rest else left
        page.append(
            platform_html(_esc(left), platforms[left], _esc(right), platforms[right])
        )
    return "\n".join([*page, "</div></body></html>"])


def warnings(case: dict) -> list[str]:
    """What is worse in *case*, as annotations of the CI run."""
    worse = [
        f"{metric} {diff}"
        for metric, _, _, diff, _, result in map(cells, case["rows"])
        if result == "worse"
    ]
    if case["compliance_result"] == "worse":
        worse.append("ST 2110-21 compliance")
    return [f"::warning title=Build B is worse::{case['title']}: {w}" for w in worse]


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("logs", type=Path, help="the log directory of the pytest run")
    parser.add_argument("-o", "--output", default="performance_report.html")
    parser.add_argument("--run-url", default="", help="the CI run")
    args = parser.parse_args()
    cases = [
        json.loads(f.read_text()) for f in sorted(args.logs.glob("compare/*.json"))
    ]
    if not cases:
        raise SystemExit(f"No comparison in {args.logs}")
    page = html(cases, _load_per_host_platforms(str(args.logs)), args.run_url)
    Path(args.output).write_text(page)
    print(markdown(cases))
    # stdout goes to the summary, where the runner finds no annotation.
    for warning in (w for case in cases for w in warnings(case)):
        print(warning, file=sys.stderr)


if __name__ == "__main__":
    main()
