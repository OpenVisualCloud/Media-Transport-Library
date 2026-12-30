#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-3-Clause
# Copyright(c) 2026 Intel Corporation
"""Generate the HTML performance report of a pytest session.

Usage:
    python generate_report.py logs/performance/latest [-o report.html]
        [--json results.json] [--branch B] [--commit SHA] [--run-id ID [--run-url URL]]

Reads the JSON file that each case of tests/dual/performance saves in results/, and the
platform configuration of the hosts. --json writes the results of all cases to one file,
for other programs: its keys do not change without a reason.
"""

import argparse
import json
import os
import re
import sys
from datetime import datetime, timezone
from pathlib import Path


def _load_per_host_platforms(directory: str) -> dict[str, dict]:
    """Load ``<hostname>_platform_config.json`` files from *directory*."""
    result: dict[str, dict] = {}
    if not os.path.isdir(directory):
        return result
    for fn in os.listdir(directory):
        if fn.endswith("_platform_config.json"):
            hostname = fn.replace("_platform_config.json", "")
            try:
                with open(os.path.join(directory, fn)) as f:
                    result[hostname] = json.load(f)
            except (json.JSONDecodeError, OSError):
                pass
    return result


# ── HTML ──────────────────────────────────────────────────────────────


def _esc(s: str) -> str:
    return s.replace("&", "&amp;").replace("<", "&lt;").replace(">", "&gt;")


def _attr(s: str) -> str:
    """*s* escaped for an HTML attribute in double quotes."""
    return _esc(s).replace('"', "&quot;")


def _anchor(case: str) -> str:
    """The id of the card of *case*."""
    return "case-" + re.sub(r"[^a-z0-9]+", "-", case.lower()).strip("-")


def _compliance_cell(compliance: dict | None, anchor: str) -> str:
    """The cell of an EBU LIST verdict: the streams that are narrow out of all, with the
    whole line as a tooltip.  It links to *anchor*, the card with the captures."""
    if not compliance:
        return '<td class="n">\u2014</td>'
    tip = _attr(compliance["text"])
    if "narrow" not in compliance:
        return f'<td class="n" title="{tip}">not judged</td>'
    narrow, streams = compliance["narrow"], compliance["streams"]
    clean = narrow == streams and compliance["judged"]
    return (
        f'<td class="n" title="{tip}"><a href="#{anchor}" '
        f'style="color:var(--{"green" if clean else "red"});font-weight:600">'
        f"{narrow}/{streams}{'' if clean else ' \u26a0'}</a></td>"
    )


def _tput(mbps: float) -> str:
    if mbps <= 0:
        return "—"
    return f"{mbps / 1000:.2f} Gb/s" if mbps >= 1000 else f"{mbps:.1f} Mb/s"


def _load(sessions: int, cores: int) -> str:
    return f"{sessions} on {cores} core{'s' if cores > 1 else ''}"


def _kv_table(title: str, rows: list[tuple[str, str]]) -> str:
    lines = [
        f'<div class="section-title">{title}</div>',
        '<table class="kv"><tr><th>Parameter</th><th>Value</th></tr>',
    ]
    for k, v in rows:
        lines.append(f"<tr><td>{k}</td><td>{v}</td></tr>")
    lines.append("</table>")
    return "\n".join(lines)


def html_head(title: str, generated: str, css: str = "") -> str:
    """The start of a report page: its style with *css* added, and a header with
    *title* (HTML)."""
    head = _CSS.replace("{{CSS}}", css)
    return head.replace("{{TITLE}}", title).replace("{{TS}}", generated)


_SW_KEYS = [
    "sw_configuration",
    ("OS", "os"),
    ("Kernel", "kernel"),
    ("BIOS Version", "bios_version"),
    ("Microcode", "microcode"),
    ("MTL Version", "mtl_version"),
    ("DPDK Version", "dpdk_driver"),
    ("ICE Version", "ice_version"),
    ("DDP Version", "ddp_version"),
    ("BIOS VT-X &amp; VT-D", "bios_vtx_vtd"),
    ("Isolated CPUs", "isolcpus"),
    ("Hugepages", "hugepages"),
    ("CPU Governor", "cpu_cores"),
    ("NUMA Balancing", "numa_balancing"),
    ("IRQ Balance", "irq_balance"),
    ("Max C-State", "max_cstate"),
]
_HW_KEYS = [
    "hw_configuration",
    ("Server (Platform)", "server"),
    ("Processor Sockets", "processor_sockets"),
    ("CPU", "cpu"),
    ("Hyper-Threading (SMT)", "hyper_threading"),
    ("Turbo Boost", "turbo_boost"),
    ("TDP", "tdp"),
    ("NUMA Nodes", "numa_nodes"),
    ("Memory (RAM)", "memory"),
    ("Storage", "storage"),
    ("NIC", "nic"),
]


def _config_rows(plat, keys):
    section = plat.get(keys[0], {})
    return [(label, section.get(key, "N/A")) for label, key in keys[1:]]


def _side_by_side(title_l, rows_l, title_r, rows_r) -> str:
    """Two key/value tables next to each other."""
    return "\n".join(
        [
            '<div class="side-by-side">',
            f"<div>{_kv_table(title_l, rows_l)}</div>",
            f"<div>{_kv_table(title_r, rows_r)}</div>",
            "</div>",
        ]
    )


def platform_html(left_label: str, left: dict, right_label: str, right: dict) -> str:
    """The SW and HW configuration of two hosts, from their <host>_platform_config.json."""
    return "\n".join(
        _side_by_side(
            f"{kind} Configuration — {left_label}",
            _config_rows(left, keys),
            f"{kind} Configuration — {right_label}",
            _config_rows(right, keys),
        )
        for kind, keys in (("SW", _SW_KEYS), ("HW", _HW_KEYS))
    )


_PASS_CRITERIA = (
    "A run passes when every session averages at least 99 % of the frame rate. The worst "
    "10 % of a session's stat dumps (at least one) are left out of its average. A run does "
    "not pass when MTL flags any frame of the sender against the ST 2110-21 VRX model "
    "(“VRX may break”), or when its sessions use more cores than the load says. An RX "
    "session below 99 % of the frame rate still passes when its sender was ramping up: it "
    "must reach 99 % by the end and get at least 99 % of what was sent."
)
_NOTE = (
    "A case carries its goal when a run with the sessions of the goal passes on its cores. "
    "MTL can fail one run; the second failure is red. <b>Not decided</b>: the network, the "
    "sender or a host decided the runs, so they do not show a fault of MTL. "
    "<b>Most sessions</b>: what MTL carried when sessions were added to a running stream, "
    "with the rate of each port and what stopped it. <b>Line rate</b>: the ports were full, so "
    "MTL can carry more. It fails nothing. "
    "<b>Loop</b>: what the busiest scheduler needed for one pass, in ns, next to the value "
    "of the goal; it fails nothing. <b>Rate</b>: the mean on one port of the measured host. "
    "<b>ST 2110-21</b>: the streams that EBU LIST judged narrow, of those captured in a run "
    "after the result; in RX, its sender's. Redundant cases are not judged."
)


def _most(case: dict) -> str:
    """The most sessions that *case* carried in flight, and what stopped it."""
    if not (achieved := case.get("achieved")):
        return "—"
    gbps = " + ".join(f"{rate / 1000:.1f}" for rate in achieved["ports_mbps"])
    return (
        f"<b>{_load(achieved['sessions'], achieved['cores'])}</b><br>"
        f"{gbps} Gb/s<br><small>limit: {_esc(achieved['limit'])}</small>"
    )


def _row(case: dict) -> str:
    """The row of *case* in the table: its goal, and its last run, which decided it."""
    runs = case["runs"]
    last = runs[-1] if runs else {}
    goal = case["goal"]
    ok = case["result"] == "carried" or not goal and all(r["passed"] for r in runs)
    loop, change = last.get("loop_ns"), ""
    if goal and loop:
        change = f" / {goal[2]} ({100 * (loop - goal[2]) / goal[2]:+.0f} %)"
    if goal:
        load, result, tries = _load(*goal[:2]), case["result"], str(len(runs))
    else:
        load, tries = "none", str(len(runs))
        result = "<br>".join(
            f"{_load(r['sessions'], r['cores'])}: {'✓' if r['passed'] else '✗'}"
            for r in runs
        )
    if len(runs) > 1 and goal:
        tries = f"\u26a0 {tries}"
    anchor = _anchor(case["case"])
    return (
        f'<tr class="{"p" if ok else "f"}">'
        f'<td><a href="#{anchor}">{_esc(case["case"])}</a></td>'
        f'<td class="n">{load}</td><td class="ms">{result}</td>'
        f'<td class="n">{_most(case)}</td>'
        f'<td class="n">{tries}</td><td class="n">{last.get("cores_used", "—")}</td>'
        f'<td class="n">{loop or "—"}{change}</td>'
        f'<td class="n">{_tput(last.get("mbps", 0))}</td>'
        f"{_compliance_cell(case['compliance'], anchor)}</tr>"
    )


def _card(case: dict) -> str:
    """What the table has no place for: each run, the captures, the command."""
    p = [
        f'<details id="{_anchor(case["case"])}"><summary>{_esc(case["case"])} — '
        f'<b>{case["result"]}</b></summary><div class="db">'
        '<table class="st"><thead><tr><th>Run</th><th>Result</th><th>Load</th>'
        "<th>Cores</th><th>Loop (ns)</th><th>Decided by</th><th>Detail</th></tr></thead>"
    ]
    for n, run in enumerate(case["runs"] + case["above_goal"], 1):
        p.append(
            f'<tr class="{"p" if run["passed"] else "f"}"><td>{n}</td>'
            f"<td>{'✓' if run['passed'] else '✗'}</td>"
            f"<td>{_load(run['sessions'], run['cores'])}</td>"
            f"<td>{run.get('cores_used', '—')}</td><td>{run.get('loop_ns') or '—'}</td>"
            f"<td>{run['decided_by']}</td><td>{_esc(run['detail'])}</td></tr>"
        )
    p.append("</table>")
    if case["dma"]:
        p.append(f"<p><b>DMA of the measured host:</b> {_esc(case['dma'])}</p>")
    if verdict := case["compliance"]:
        p.append(f"<p><b>ST 2110-21 (EBU LIST):</b> {_esc(verdict['text'])}</p>")
        for group in verdict.get("groups", []):
            saved = group["saved"] and f", report: compliance/{group['saved']}"
            p.append(
                f'<p><a href="{_attr(group["url"])}">{_esc(group["group"])}</a>: '
                f"{group['narrow']}/{group['streams']} narrow{_esc(saved)}</p>"
            )
        for bad in verdict.get("failed", []):
            p.append(
                f'<p>Not narrow: <a href="{_attr(bad["url"])}">{_esc(bad["stream"])}</a> '
                f"({_esc(bad['found'])})</p>"
            )
    if command := case.get("command"):
        short = re.sub(r"\S*/RxTxApp/build/RxTxApp", "RxTxApp", command)
        p.append(f'<div class="cm"><b>Command:</b> <code>{_esc(short)}</code></div>')
        config = _esc(json.dumps(case["config"], indent=2))
        p.append(f'<div class="cfg"><b>config.json:</b><pre>{config}</pre></div>')
    p.append("</div></details>")
    return "\n".join(p)


def host_facts(platform: dict) -> dict:
    """What of a host can change a result, for "hosts" of the JSON file. A value that is
    not known has no key."""
    sw = platform.get("sw_configuration", {})
    hw = platform.get("hw_configuration", {})
    facts = {
        "cpu": hw.get("cpu"),
        "kernel": sw.get("kernel"),
        "microcode": sw.get("microcode"),
        "bios": sw.get("bios_version"),
        "nic": hw.get("nic"),
        "driver": sw.get("ice_version"),
        "firmware": hw.get("firmware_version"),
    }
    return {k: v for k, v in facts.items() if v and v != "N/A"}


def _started_at(logs: Path) -> str:
    """The start of the session in UTC, from the name of its log directory, or ""."""
    try:
        start = datetime.fromisoformat(logs.resolve().name)
    except ValueError:
        return ""
    return start.astimezone(timezone.utc).isoformat()


def _nic_rows(host: dict, platform: dict) -> list[tuple[str, str]]:
    """The NIC of *host*, "sut" or "companion" of a case."""
    hw = platform.get("hw_configuration", {})
    return [
        ("VFs", _esc(", ".join(host["vfs"]))),
        ("Firmware Version", _esc(hw.get("firmware_version") or "N/A")),
        ("NUMA Node", _esc(str(hw.get("nic_numa") or "N/A"))),
    ]


def _generate_html(cases: list[dict], per_host: dict, run_rows: list) -> str:
    # A redundant case has the VFs of both ports.
    widest = max(cases, key=lambda c: len(c["sut"]["vfs"]))
    sut, companion = widest["sut"], widest["companion"]
    settings = sorted({c["settings"] for c in cases if c["settings"]})
    p = [
        html_head(
            "MTL ST2110 VF Performance Report", f"{datetime.now():%Y-%m-%d %H:%M}"
        ),
        '<div class="sec"><h2>Results</h2>',
    ]
    if settings:
        p.append(
            f"<p><b>\u26a0 Other settings than the goals: {_esc('; '.join(settings))}. "
            "The results judge these settings and not MTL.</b></p>"
        )
    p.append(
        '<table class="mx"><thead><tr><th>Case</th><th>Goal</th><th>Result</th>'
        "<th>Most sessions</th><th>Runs</th><th>Cores</th><th>Loop / goal</th><th>Rate</th>"
        "<th>ST 2110-21</th></tr></thead><tbody>"
    )
    p += map(_row, cases)
    p.append(f"</tbody></table><p><small>{_NOTE}</small></p></div>")
    p.append('<div class="sec"><h2>Details</h2>')
    p += map(_card, cases)
    p.append('</div><div class="sec"><h2>Test Information</h2>')
    p.append(
        _kv_table(
            "Test Details",
            [
                *run_rows,
                ("Standard", "SMPTE ST 2110-20 (Uncompressed Video)"),
                ("Video", "YUV 4:2:2 10-bit, GPM packing, narrow sender, unicast"),
                ("Pass Criteria", _PASS_CRITERIA),
                (
                    "Measurement Window",
                    "The 10 s stat dumps of steady traffic. The dumps in which "
                    "sessions start or stop are left out.",
                ),
            ],
        )
    )
    labels = f"{_esc(sut['name'])} [DUT]", _esc(companion["name"])
    platforms = [per_host.get(host["name"], {}) for host in (sut, companion)]
    p.append(platform_html(labels[0], platforms[0], labels[1], platforms[1]))
    p.append(
        _side_by_side(
            f"NIC Configuration — {labels[0]}",
            _nic_rows(sut, platforms[0]),
            f"NIC Configuration — {labels[1]}",
            _nic_rows(companion, platforms[1]),
        )
    )
    p.append("</div></div></body></html>")
    return "\n".join(p)


def _annotation(case: dict) -> str:
    """The line of *case* on the page of the CI run, or "" when its first run passed."""
    runs = case["runs"]
    if not case["goal"] or (case["result"] == "carried" and len(runs) == 1):
        return ""
    first = runs[0]["detail"] if runs else "no run ended"
    if case["settings"]:
        first += f" (with other settings: {case['settings']})"
    if case["result"] == "carried":
        return (
            f"::warning title=Second try::{case['case']}: carried its goal in run "
            f"{len(runs)}. Run 1: {first}"
        )
    return (
        f"::error title=Goal {case['result']}::{case['case']}: "
        f"{_load(*case['goal'][:2])}. Run 1: {first}"
    )


_CSS = """<!DOCTYPE html>
<html lang="en"><head><meta charset="utf-8">
<title>MTL Performance Report</title>
<style>
:root{
  --brand:#16213e;--brand-light:#1a2744;--accent:#2980b9;
  --green:#27ae60;--red:#e74c3c;
  --bg:#f4f6f9;--card:#fff;--border:#e2e6ed;
  --text:#2c3e50;--text-muted:#6c7a8d;
  --radius:8px;--shadow:0 2px 6px rgba(22,33,62,.08);
  --font-mono:'SF Mono',Monaco,Consolas,'Liberation Mono',monospace;
}
*{margin:0;padding:0;box-sizing:border-box}
body{font:14px/1.6 'Inter',system-ui,-apple-system,'Segoe UI',sans-serif;
  background:var(--bg);color:var(--text)}
.w{max-width:1440px;margin:0 auto;padding:24px 32px}

/* ── Header ── */
.hdr{background:linear-gradient(135deg,var(--brand) 0%,var(--brand-light) 100%);
  color:#fff;padding:28px 32px;border-radius:var(--radius);margin-bottom:28px;
  box-shadow:var(--shadow);text-align:center}
.hdr h1{font-size:1.7em;font-weight:700;letter-spacing:-.02em;margin:0}
.hdr .sub{font-size:.82em;color:rgba(255,255,255,.7);margin-top:4px;font-weight:400}

/* ── Sections ── */
.sec{background:var(--card);border-radius:var(--radius);padding:20px 24px;
  margin-bottom:20px;box-shadow:var(--shadow);border:1px solid var(--border)}
.sec h2{font-size:1.15em;color:var(--brand);margin:0 0 16px;padding-bottom:10px;
  border-bottom:2px solid var(--accent);letter-spacing:-.01em}

/* ── FPS sub-headings ── */
h3{font-size:1em;font-weight:600;color:var(--accent);margin:20px 0 10px;
  padding:8px 16px;background:linear-gradient(90deg,#eaf2fb 0%,transparent 100%);
  border-left:3px solid var(--accent);border-radius:2px 4px 4px 2px}
.sec h3:first-of-type{margin-top:4px}

/* ── KV tables (platform info) ── */
table.kv{width:100%;min-width:320px;border-collapse:collapse;background:var(--card);
  border-radius:6px;overflow:hidden;border:1px solid var(--border)}
table.kv th{text-align:center;background:var(--brand);color:#fff;
  padding:9px 14px;font-size:.82em;font-weight:600;letter-spacing:.03em;text-transform:uppercase}
table.kv td{padding:7px 14px;border-bottom:1px solid var(--border);font-size:.84em}
table.kv td:first-child{font-weight:600;background:#f8f9fb;white-space:nowrap;width:40%;color:var(--text)}
table.kv td:last-child{white-space:normal;word-break:break-word;min-width:200px;color:var(--text-muted)}
table.kv tr:last-child td{border-bottom:none}
.side-by-side{display:flex;gap:24px;flex-wrap:wrap;align-items:flex-start}
.side-by-side>div{flex:1 1 45%;min-width:380px}

/* ── Results tables ── */
table.mx{width:100%;border-collapse:collapse;background:var(--card);
  border-radius:6px;overflow:hidden;border:1px solid var(--border)}
table.mx th{background:var(--brand);color:#fff;padding:10px 14px;text-align:left;
  font-size:.8em;font-weight:600;letter-spacing:.03em;text-transform:uppercase}
table.mx td{padding:9px 14px;border-bottom:1px solid var(--border);font-size:.84em}
table.mx tr:last-child td{border-bottom:none}
table.mx tr:hover{background:#f0f4fa}
table.mx tr:nth-child(even){background:#fafbfc}
table.mx tr:nth-child(even):hover{background:#f0f4fa}
td.n{text-align:center;font-variant-numeric:tabular-nums}
td.ms{text-align:center;font-weight:700;color:var(--green)}
tr.f td{background:#fdecea}
tr.f td.ms{color:var(--red)}

/* ── Detail cards ── */
details{background:var(--card);border-radius:var(--radius);margin:8px 0;
  border:1px solid var(--border);overflow:hidden}
details summary{padding:12px 16px;cursor:pointer;font-size:.88em;
  background:#f8f9fb;transition:background .15s}
details summary:hover{background:#eef1f6}
details[open] summary{border-bottom:1px solid var(--border)}
.db{padding:16px}
.ig{display:grid;grid-template-columns:repeat(auto-fit,minmax(220px,1fr));
  gap:10px;margin-bottom:14px}
.ig>div{background:#f8f9fb;padding:10px 14px;border-radius:6px;
  font-size:.84em;border:1px solid var(--border)}
.ig>div b{display:block;font-size:.78em;color:var(--text-muted);
  text-transform:uppercase;letter-spacing:.03em;margin-bottom:2px}
.cm{background:#f0f4ff;padding:10px 14px;border-radius:6px;margin-bottom:12px;
  font-size:.82em;word-break:break-all;border:1px solid #d6e0f0}
.cm code{font-family:var(--font-mono);font-size:.93em}
.cfg{background:#f8faf8;border:1px solid #d4e4d4;padding:10px 14px;
  border-radius:6px;margin-bottom:12px;font-size:.82em}
.cfg pre{margin:8px 0 0;padding:12px;background:var(--brand);color:#e0e0e0;
  border-radius:4px;overflow-x:auto;cursor:text;user-select:all;line-height:1.5}
.cfg code{font-family:var(--font-mono);font-size:.93em}

/* ── The runs of a case ── */
table.st{width:100%;border-collapse:collapse;font-size:.83em}
table.st th{background:#f0f4fa;padding:7px 12px;text-align:left;font-weight:600;color:var(--text-muted)}
table.st td{padding:5px 12px;border-bottom:1px solid #f0f0f0}
table.st tr.p td:nth-child(2){color:var(--green);font-weight:600}
table.st tr.f td:nth-child(2){color:var(--red);font-weight:600}

.section-title{font-weight:700;font-size:15px;margin:20px 0 6px;color:var(--text)}{{CSS}}
@media print{body{background:#fff}.w{max-width:100%}
  .sec{box-shadow:none;border:1px solid #ddd}}
</style></head><body><div class="w">
<div class="hdr">
<h1>{{TITLE}}</h1>
<div class="sub">Generated {{TS}}</div>
</div>
"""


# ── Main ──────────────────────────────────────────────────────────────


def main():
    ap = argparse.ArgumentParser(description="Generate the HTML performance report")
    ap.add_argument("logs", type=Path, help="The log directory of the pytest session")
    ap.add_argument(
        "-o", "--output", default="performance_report.html", help="Output HTML file"
    )
    ap.add_argument("--json", help="Write the results of all cases to this file")
    ap.add_argument("--branch", default="", help="MTL branch the tests ran on")
    ap.add_argument("--commit", default="", help="MTL commit the tests ran on")
    ap.add_argument("--run-id", default="", help="CI run ID")
    ap.add_argument("--run-url", default="", help="CI run URL, links the run ID")
    args = ap.parse_args()

    cases = [json.loads(f.read_text()) for f in args.logs.glob("results/*.json")]
    if not cases:
        sys.exit(f"No results in {args.logs}/results")
    cases.sort(key=lambda c: (" MC" in c["case"], "REDUNDANT" in c["case"], c["case"]))

    run_id = _esc(args.run_id)
    if args.run_url:
        run_id = f'<a href="{_attr(args.run_url)}">{run_id}</a>'
    rows = [
        ("MTL Branch", _esc(args.branch)),
        ("MTL Commit", _esc(args.commit)),
        ("CI Run ID", run_id),
    ]
    platforms = _load_per_host_platforms(str(args.logs))
    html = _generate_html(cases, platforms, rows)
    Path(args.output).write_text(html)
    if args.json:
        keep = [
            {k: v for k, v in c.items() if k not in ("command", "config")}
            for c in cases
        ]
        run = {
            "schema": 2,
            "branch": args.branch,
            "commit": args.commit,
            "run_url": args.run_url,
            "started_at": _started_at(args.logs),
            "hosts": {
                role: {"name": name, **host_facts(platforms.get(name, {}))}
                for role in ("sut", "companion")
                for name in [cases[0][role]["name"]]
            },
        }
        Path(args.json).write_text(json.dumps({**run, "cases": keep}, indent=1))
    for case in cases:
        if line := _annotation(case):
            print(line)
        achieved = case.get("achieved")
        if achieved and achieved["sessions"] > case["goal"][0]:
            print(
                f"::notice title=Above the goal::{case['case']}: carried "
                f"{_load(achieved['sessions'], achieved['cores'])} in flight, limit: "
                f"{achieved['limit']}"
            )
    print(f"Report: {args.output}  ({len(cases)} cases)")


if __name__ == "__main__":
    main()
