# SPDX-License-Identifier: BSD-3-Clause
# Copyright 2026 Intel Corporation
"""The numbers that the performance tests read from real logs stay the same.

data/perf/ has three cases of the nightly sweep, cut to the lines that the parsers
read: a single-core RX, a TX whose app did not start two times (exit code 244), and a
redundant RX with DMA.  Two probes at most have the stat dumps of the apps, of two
sessions each: one that kept its rate and one that did not, when the probe had both.
"""

import json
import re
from pathlib import Path

import pytest
from common import generate_report
from common.generate_report import SweepTest, scan_logs
from common.nicctl import vf_pool_line
from mtl_engine import performance_monitoring as monitoring

DATA = Path(__file__).parent / "data" / "perf"
EXPECTED = json.loads((DATA / "expected.json").read_text())
PACED_FPS = 60000 / 1001
SESSIONS = 2
CASE = "RX SC @ 59fps / 1080p"  # of good_night


def _report(sample, tmp_path):
    """What the HTML report takes from *sample*."""
    logs = tmp_path / "2026-12-23T02-00-58" / "tests"
    logs.mkdir(parents=True)
    (logs / "case.log").write_text((DATA / f"{sample}.txt").read_text())
    (case,), _, _ = scan_logs(str(tmp_path))
    return {
        "case": case.key,
        "sessions": case.max_sessions,
        "cores": case.cores_used,
        "core_ids": case.core_ids,
        "Mb/s": [
            case.measured_dev_tx,
            case.measured_dev_rx,
            case.companion_dev_tx,
            case.companion_dev_rx,
        ],
        "probes": [list(step) for step in case.steps],
        "compliance": case.compliance,
        "captures": len(case.compliance_links),
    }


def _probes(sample):
    """The verdict of _run_iteration() on each probe of *sample* with stat dumps."""
    text = (DATA / f"{sample}.txt").read_text()
    for probe in re.split(r"^.*(?=\[(?:BSEARCH|CORES)\] )", text, flags=re.M)[1:]:
        apps = {}
        for line in probe.splitlines():
            if m := re.match(r"((?:companion )?[TR]X): (MTL: .*)", line):
                apps.setdefault(m[1], []).append(m[2])
        if not apps:
            continue
        sender = apps.get("TX") or apps["companion TX"]
        ok, count, details = monitoring.monitor_tx_fps(
            sender, PACED_FPS, SESSIONS, max_drop_pct=0.10
        )
        vrx = monitoring.tx_vrx(sender, details["window"])
        if "RX" in apps:
            ok, count, details = monitoring.monitor_rx_fps(
                apps["RX"],
                PACED_FPS,
                SESSIONS,
                max_drop_pct=0.10,
                sent=monitoring.sent_at_rate(details),
            )
        cores = monitoring.data_cores(apps.get("TX") or apps["RX"], details["window"])
        yield {
            "probe": probe.split(" session")[0],
            "passed": ok,
            "sessions at rate": count,
            "fps": {
                str(s): [round(v, 2) for v in fps]
                for s, fps in details["session_fps_history"].items()
            },
            "vrx": list(vrx),
            "lcores": sorted(cores.values()),
        }


@pytest.mark.parametrize("sample", EXPECTED)
def test_the_report_reads_the_same_result(sample, tmp_path):
    assert _report(sample, tmp_path) == EXPECTED[sample]["report"]


@pytest.mark.parametrize("sample", EXPECTED)
def test_the_same_fps_give_the_same_verdict(sample):
    assert list(_probes(sample)) == EXPECTED[sample]["probes"]


def test_the_report_names_the_ports_and_the_dma_of_each_host(tmp_path):
    logs = tmp_path / "2026-12-23T02-00-58"
    logs.mkdir()
    pools = "".join(
        f"2026-12-23 02:01:30.009 nic_port_list INFO "
        f"{vf_pool_line(host, port, pf, vfs)}\n"
        for host, port, pf, vfs in (
            ("sut", "primary", "0000:15:00.0", ["0000:15:01.0", "0000:15:01.1"]),
            ("sut", "redundant", "0000:15:00.1", ["0000:15:11.0"]),
            ("companion", "primary", "0000:16:00.0", ["0000:16:01.0"]),
        )
    )
    (logs / "pytest.log").write_text(pools + (DATA / "redundant.txt").read_text())

    _, _, hosts = scan_logs(str(tmp_path))

    assert [(h.name, h.role, h.ports) for h in hosts] == [
        ("companion", "companion", [("0000:16:00.0", "0000:16:01.0")]),
        (
            "sut",
            "dut",
            [("0000:15:00.0", "0000:15:01.0"), ("0000:15:00.1", "0000:15:11.0")],
        ),
    ]
    assert [h.dma for h in hosts] == [
        None,
        ("0000:00:01.0,0000:05:01.0", "0", "SAME"),
    ]


def test_the_report_names_the_video_of_the_tests_that_ran():
    tests = [
        SweepTest(tested_side="RX", mode="SC", resolution=resolution, fps=fps)
        for resolution, fps in (("2160p", 25), ("1080p", 59), ("1080p", 59))
    ]
    page = generate_report._generate_html(tests, {}, [])
    assert "<td>1080p at 59.94 fps, 2160p at 25 fps</td>" in page
    assert "1920" not in page and "59.34" not in page


@pytest.fixture
def night(tmp_path, monkeypatch, capsys):
    """Report on a night whose case CASE gave *sessions*; the history of main takes it.
    Return whether the report warns, in the output and in its page."""
    log = (DATA / "good_night.txt").read_text()
    case = tmp_path / "logs" / "2026-12-23T02-00-58" / "tests" / "case.log"
    case.parent.mkdir(parents=True)

    def run(sessions, *args):
        case.write_text(log.replace("Sweep: max 28 ", f"Sweep: max {sessions} "))
        page = tmp_path / "report.html"
        history = str(tmp_path / "main.json")
        argv = ["report", str(tmp_path / "logs"), "-o", str(page)]
        argv += ["--history-main", history, "--history-main-out", history, *args]
        monkeypatch.setattr("sys.argv", argv)
        generate_report.main()
        warns = "::warning title=Performance drop::" in capsys.readouterr().out
        assert (f"\u26a0 {sessions}" in page.read_text()) is warns
        return warns

    entry = {"sessions": 36, "date": "", "url": "", "commit": "", "settings": ""}
    history = {"method": 1, "run_id": "1", "run_url": ""}
    history["cases"] = {CASE: {"last": entry, "best": entry}}
    run.history = tmp_path / "main.json"
    run.history.write_text(json.dumps(history))
    return run


@pytest.mark.parametrize(
    "nights, warnings",
    [
        # One low night hides nothing; the second one makes the level the usual one.
        ([28, 28, 28], [True, True, False]),
        ([4, 36, 30, 20, 10], [True, False, True, True, True]),
        ([35, 34, 33, 36], [False, False, False, False]),
    ],
)
def test_a_count_far_below_the_usual_ones_gives_a_warning(night, nights, warnings):
    assert not any(night(36) for _ in range(10))
    assert [night(sessions) for sessions in nights] == warnings


def test_no_warning_before_five_runs_show_what_is_usual(night):
    assert [night(n) for n in (36, 36, 36, 36, 20, 20)] == [False] * 5 + [True]


def test_no_warning_for_a_run_with_other_settings_than_those_of_main(night):
    for _ in range(10):
        night(36, "--settings", "test_time=120")
    assert not night(20, "--settings", "test_time=60")


def test_a_history_keeps_the_last_ten_counts(night):
    for sessions in range(25, 37):
        night(sessions)
    recent = json.loads(night.history.read_text())["recent"]
    assert recent == {CASE: [*range(27, 37)]}
