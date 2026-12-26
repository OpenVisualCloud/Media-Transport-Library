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
